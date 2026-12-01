// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "cgen_llvm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "gtest/gtest.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "sim_compile_workers.hpp"
#include "sim_native_rt.hpp"

TEST(CgenLlvm, EmptyPackedKernelCanBeSealed) {
  for (bool track_changed : {false, true}) {
    Cgen_llvm   kernel("empty_packed", std::vector<std::pair<uint32_t, bool>>{});
    std::string error;
    const auto  path = std::filesystem::temp_directory_path() / "livehd-empty-packed.bc";
    ASSERT_TRUE(kernel.write_bitcode(path.string(), error, track_changed)) << error;
    auto buffer = llvm::MemoryBuffer::getFile(path.string());
    ASSERT_TRUE(buffer);
    llvm::LLVMContext context;
    auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
    ASSERT_TRUE(module);
    EXPECT_FALSE(llvm::verifyModule(**module));
    for (const auto& function : **module) {
      for (const auto& block : function) {
        for (const auto& instruction : block) {
          EXPECT_FALSE(llvm::isa<llvm::LoadInst>(instruction));
          EXPECT_FALSE(llvm::isa<llvm::StoreInst>(instruction));
        }
      }
    }
    std::filesystem::remove(path);
  }
}

TEST(CgenLlvm, ConcatCoalescesRepeatedContiguousSlices) {
  Cgen_llvm                     kernel("concat_slices", Cgen_llvm::State_layout{9, {{0, 64, true}}});
  std::vector<Cgen_llvm::Value> lanes;
  for (unsigned repeat = 0; repeat < 16; ++repeat) {
    for (unsigned bit = 49; bit-- > 17;) {
      lanes.push_back(kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(0), kernel.constant(64, bit), 1, true));
    }
  }
  std::string error;
  const auto  result = kernel.concat(lanes);
  ASSERT_EQ(result.width, 512u);
  ASSERT_TRUE(kernel.add_state_output(1, 1, result, {}, error)) << error;
  const auto dir     = std::filesystem::temp_directory_path();
  const auto bitcode = dir / "livehd-concat-slices.bc";
  ASSERT_TRUE(kernel.write_bitcode(bitcode.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(bitcode.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  size_t shifts = 0;
  for (const auto& function : **module) {
    for (const auto& block : function) {
      for (const auto& instruction : block) {
        shifts += instruction.isShift();
      }
    }
  }
  // Reconstructing a repeated 32-bit bus must not retain hundreds of bit shifts.
  EXPECT_LT(shifts, 32u);
  const auto object = dir / "livehd-concat-slices.o";
  ASSERT_TRUE(kernel.write_object(object.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object.string(), error)) << error;
  const auto fn = objects.lookup("concat_slices", error);
  ASSERT_NE(fn, nullptr) << error;
  for (const uint64_t input : {uint64_t{0}, ~uint64_t{0}, uint64_t{0x243f6a8885a308d3}, uint64_t{0xdeadbeef12345678}}) {
    uint64_t state[9] = {input};
    fn(state, nullptr);
    const uint64_t lane = (input >> 17) & 0xffffffff;
    for (size_t word = 1; word < 9; ++word) {
      EXPECT_EQ(state[word], lane | (lane << 32));
    }
  }
  std::filesystem::remove(bitcode);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, ConcatPreservesExtensionsGapsAndLaneOrder) {
  Cgen_llvm   kernel("concat_mixed", Cgen_llvm::State_layout{4, {{0, 8, false}}});
  const auto  input    = kernel.input(0);
  const auto  low      = kernel.resize(input, 4, true);
  const auto  high     = kernel.binary(Cgen_llvm::Binary_op::lshr, input, kernel.constant(8, 4), 4, true);
  const auto  extended = kernel.resize(input, 16, false);
  const auto  sign     = kernel.binary(Cgen_llvm::Binary_op::lshr, extended, kernel.constant(16, 8), 8, true);
  const auto  swapped  = kernel.concat({low, high});
  const auto  mixed    = kernel.concat({sign, kernel.constant(3, 5), high, kernel.constant(1, 0), low});
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(1, 1, swapped, {}, error)) << error;
  ASSERT_TRUE(kernel.add_state_output(2, 2, mixed, {}, error)) << error;
  ASSERT_EQ(kernel.concat({}).width, 0u);
  const auto object = std::filesystem::temp_directory_path() / "livehd-concat-mixed.o";
  ASSERT_TRUE(kernel.write_object(object.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object.string(), error)) << error;
  const auto fn = objects.lookup("concat_mixed", error);
  ASSERT_NE(fn, nullptr) << error;
  for (uint64_t input_bits = 0; input_bits < 256; ++input_bits) {
    uint64_t state[] = {input_bits, 0, 0, 0};
    fn(state, nullptr);
    EXPECT_EQ(state[1], ((input_bits & 15) << 4) | (input_bits >> 4));
    const uint64_t upper = (input_bits & 128) ? 255 : 0;
    EXPECT_EQ(state[2], (upper << 12) | (5 << 9) | ((input_bits >> 4) << 5) | (input_bits & 15));
  }
  std::filesystem::remove(object);
}

TEST(CgenLlvm, StructuredBitMuxesShareWordSelects) {
  Cgen_llvm::State_layout layout{
      11,
      {{0, 512, true}, {8, 4, true}}
  };
  Cgen_llvm                     kernel("structured_mux_words", layout);
  std::vector<Cgen_llvm::Value> selectors;
  for (unsigned bit = 0; bit < 4; ++bit) {
    selectors.push_back(kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(1), kernel.constant(4, bit), 1, true));
  }
  std::vector<Cgen_llvm::Value> lanes, mixed;
  for (unsigned bit = 32; bit-- > 0;) {
    std::vector<Cgen_llvm::Value> level;
    for (unsigned input = 0; input < 16; ++input) {
      level.push_back(kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(0), kernel.constant(512, input * 32 + bit), 1, true));
    }
    for (unsigned stage = 0; stage < 4; ++stage) {
      for (size_t arm = 0; arm < level.size() / 2; ++arm) {
        level[arm] = kernel.mux(selectors[stage], level[2 * arm], level[2 * arm + 1], 1, true);
      }
      level.resize(level.size() / 2);
    }
    lanes.push_back(level[0]);
    // Different source offsets must remain distinct, even with the same guard.
    const auto shifted = kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(0), kernel.constant(512, 32 + 31 - bit), 1, true);
    mixed.push_back(kernel.mux(selectors[0], level[0], shifted, 1, true));
  }
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(9, 9, kernel.concat(lanes), {}, error)) << error;
  ASSERT_TRUE(kernel.add_state_output(10, 10, kernel.concat(mixed), {}, error)) << error;
  const auto dir     = std::filesystem::temp_directory_path();
  const auto bitcode = dir / "livehd-structured-mux-words.bc";
  const auto object  = dir / "livehd-structured-mux-words.o";
  ASSERT_TRUE(kernel.write_bitcode(bitcode.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(bitcode.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  size_t word_selects = 0, bit_selects = 0, instructions = 0;
  for (const auto& function : **module) {
    for (const auto& block : function) {
      for (const auto& instruction : block) {
        ++instructions;
        if (llvm::isa<llvm::SelectInst>(instruction)) {
          // A word select of two loads becomes a select of their addresses
          // (or offsets) feeding one load (select_load_addresses): any
          // non-bit select is word-level routing.
          word_selects += !instruction.getType()->isIntegerTy(1);
          bit_selects  += instruction.getType()->isIntegerTy(1);
        }
      }
    }
  }
  // The aligned 16-way tree needs 15 word (or word-address) selects. The intentionally reversed
  // second output may retain scalar selections; it must not block reconstruction.
  RecordProperty("ir_instructions", instructions);
  RecordProperty("word_selects", word_selects);
  RecordProperty("bit_selects", bit_selects);
  EXPECT_GE(word_selects, 8u);  // at least the first level of the 16-way tree stays word-level
  EXPECT_LE(bit_selects, 32u);
  ASSERT_TRUE(kernel.write_object(object.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object.string(), error)) << error;
  const auto fn = objects.lookup("structured_mux_words", error);
  ASSERT_NE(fn, nullptr) << error;
  uint64_t random = 0x243f6a8885a308d3;
  for (unsigned sample = 0; sample < 64; ++sample) {
    std::array<uint64_t, 11> state{};
    std::array<uint32_t, 16> inputs{};
    for (unsigned input = 0; input < 16; ++input) {
      random           ^= random << 13;
      random           ^= random >> 7;
      random           ^= random << 17;
      inputs[input]     = static_cast<uint32_t>(random);
      state[input / 2] |= uint64_t{inputs[input]} << (32 * (input % 2));
    }
    for (unsigned select = 0; select < 16; ++select) {
      state[8] = select;
      fn(state.data(), nullptr);
      EXPECT_EQ(state[9], inputs[select]);
      uint32_t reversed = 0;
      for (unsigned bit = 0; bit < 32; ++bit) {
        reversed |= ((inputs[1] >> bit) & 1) << (31 - bit);
      }
      EXPECT_EQ(state[10], select & 1 ? reversed : inputs[select]);
    }
  }
  if (HasFailure()) {
    std::string              text;
    llvm::raw_string_ostream ir(text);
    (*module)->print(ir, nullptr);
    std::ofstream(dir / "livehd-structured-mux-words.ll") << text;
  } else {
    std::filesystem::remove(bitcode);
    std::filesystem::remove(object);
  }
}

// Conditional regions (conditionalize_selects): two outputs assigned under
// the same `if c1 ... elif c2 ... else` share one branch per level, each arm
// computes only its own work, and every combination still evaluates right.
TEST(CgenLlvm, SelectsOnOneConditionShareOneBranch) {
  Cgen_llvm  kernel("fused_regions",
                    Cgen_llvm::State_layout{
                        5,
                        {{0, 64, true}, {1, 64, true}, {2, 2, true}}
  });
  const auto a   = kernel.input(0);
  const auto b   = kernel.input(1);
  const auto c1  = kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(2), kernel.constant(2, 0), 1, true);
  const auto c2  = kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(2), kernel.constant(2, 1), 1, true);
  using Op       = Cgen_llvm::Binary_op;
  const auto mix = [&](Cgen_llvm::Value x, Cgen_llvm::Value y, uint64_t k) {  // a few dependent operations
    auto v = kernel.binary(Op::mul, x, kernel.constant(64, k), 64, true);
    v      = kernel.binary(Op::bit_xor, v, y, 64, true);
    v      = kernel.binary(Op::add, v, kernel.binary(Op::lshr, v, kernel.constant(64, 7), 64, true), 64, true);
    return kernel.binary(Op::mul, v, kernel.constant(64, k + 2), 64, true);
  };
  // x = c1 ? A1 : (c2 ? B1 : C1);  y = c1 ? A2 : (c2 ? B2 : C2)
  const auto  x = kernel.mux(c1, kernel.mux(c2, mix(a, b, 3), mix(b, a, 5), 64, true), mix(a, a, 7), 64, true);
  const auto  y = kernel.mux(c1, kernel.mux(c2, mix(b, b, 11), mix(a, b, 13), 64, true), mix(b, a, 17), 64, true);
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(3, 3, x, {}, error)) << error;
  ASSERT_TRUE(kernel.add_state_output(4, 4, y, {}, error)) << error;
  const auto dir     = std::filesystem::temp_directory_path();
  const auto bitcode = dir / "livehd-fused-regions.bc";
  ASSERT_TRUE(kernel.write_bitcode(bitcode.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(bitcode.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  size_t branches = 0, selects = 0;
  for (const auto& block : *(*module)->getFunction("fused_regions")) {
    for (const auto& instruction : block) {
      branches += llvm::isa<llvm::CondBrInst>(instruction);
      selects  += llvm::isa<llvm::SelectInst>(instruction) && instruction.getType()->isIntegerTy(64);
    }
  }
  EXPECT_EQ(branches, 2u);  // one per condition level, shared by both outputs
  EXPECT_EQ(selects, 0u);
  const auto object = dir / "livehd-fused-regions.o";
  ASSERT_TRUE(kernel.write_object(object.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object.string(), error)) << error;
  const auto fn = objects.lookup("fused_regions", error);
  ASSERT_NE(fn, nullptr) << error;
  const auto ref = [](uint64_t lhs, uint64_t rhs, uint64_t k) {
    uint64_t v = lhs * k ^ rhs;
    v          = v + (v >> 7);
    return v * (k + 2);
  };
  for (uint64_t cond = 0; cond < 4; ++cond) {
    const uint64_t va = 0x123456789abcdef0ULL + cond, vb = 0x0fedcba987654321ULL * (cond + 1);
    uint64_t       state[] = {va, vb, cond, 0, 0};
    fn(state, nullptr);
    const bool k1 = (cond & 1) != 0, k2 = (cond & 2) != 0;
    EXPECT_EQ(state[3], k1 ? ref(va, va, 7) : (k2 ? ref(vb, va, 5) : ref(va, vb, 3))) << cond;
    EXPECT_EQ(state[4], k1 ? ref(vb, va, 17) : (k2 ? ref(va, vb, 13) : ref(vb, vb, 11))) << cond;
  }
  std::filesystem::remove(bitcode);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, MuxWordLoadsPreserveTheOriginalAliasedSnapshot) {
  Cgen_llvm                     kernel("mux_snapshot",
                                       Cgen_llvm::State_layout{
                                           5,
                                           {{0, 128, true, 5}, {3, 1, true}}
  });
  std::vector<Cgen_llvm::Value> left, right, lanes;
  for (unsigned bit = 32; bit-- > 0;) {
    left.push_back(kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(0), kernel.constant(128, bit), 1, true));
    right.push_back(kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(0), kernel.constant(128, bit + 32), 1, true));
  }
  Cgen_llvm::Memory memory;
  memory.data         = 0;
  memory.bits         = 192;
  memory.size         = 1;
  memory.packed_value = true;
  kernel.bind_memory("alias", memory);
  // This resource aliases the packed state input. Its write must not move the
  // previously materialized input's snapshot when later muxes extract words.
  ASSERT_TRUE(kernel.memory_apply("alias", kernel.constant(192, 0)));
  for (size_t bit = 0; bit < left.size(); ++bit) {
    lanes.push_back(kernel.mux(kernel.input(1), left[bit], right[bit], 1, true));
  }
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(4, 4, kernel.concat(lanes), {}, error)) << error;
  const auto object = std::filesystem::temp_directory_path() / "livehd-mux-snapshot.o";
  ASSERT_TRUE(kernel.write_object(object.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object.string(), error)) << error;
  const auto fn = objects.lookup("mux_snapshot", error);
  ASSERT_NE(fn, nullptr) << error;
  for (const uint32_t a : {0u, 1u, 0xdeadbeefu, 0xffffffffu}) {
    for (const uint32_t b : {0u, 1u, 0x12345678u, 0xffffffffu}) {
      for (unsigned select = 0; select < 2; ++select) {
        uint64_t state[]     = {uint64_t{a} << 5 | uint64_t{b} << 37, uint64_t{b} >> 27, 0, select, 0};
        void*    resources[] = {state};
        fn(state, resources);
        EXPECT_EQ(state[0], 0u);
        EXPECT_EQ(state[1], 0u);
        EXPECT_EQ(state[2], 0u);
        EXPECT_EQ(state[4], select ? b : a);
      }
    }
  }
  std::filesystem::remove(object);
}

TEST(CgenLlvm, StructuredRotatedMuxesShareWordSelects) {
  Cgen_llvm                     kernel("rotated_mux_words",
                                       {
                                           {64, true},
                                           { 1, true},
                                           { 1, true},
                                           { 1, true},
                                           { 1, true}
  },
                                       true);
  std::vector<Cgen_llvm::Value> lanes;
  for (unsigned bit = 32; bit-- > 0;) {
    std::vector<Cgen_llvm::Value> level;
    for (unsigned input = 0; input < 16; ++input) {
      const unsigned packed     = 4 + input * 32 + bit;
      const unsigned source_bit = (packed % 64 + 64 - 17 * (packed / 64) % 64) % 64;
      level.push_back(kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(0), kernel.constant(64, source_bit), 1, true));
    }
    for (unsigned stage = 0; stage < 4; ++stage) {
      for (size_t arm = 0; arm < level.size() / 2; ++arm) {
        level[arm] = kernel.mux(kernel.input(stage + 1), level[2 * arm], level[2 * arm + 1], 1, true);
      }
      level.resize(level.size() / 2);
    }
    lanes.push_back(level[0]);
  }
  std::string error;
  ASSERT_TRUE(kernel.add_output(0, kernel.concat(lanes), error)) << error;
  const auto dir     = std::filesystem::temp_directory_path();
  const auto bitcode = dir / "livehd-rotated-mux-words.bc";
  const auto object  = dir / "livehd-rotated-mux-words.o";
  ASSERT_TRUE(kernel.write_bitcode(bitcode.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(bitcode.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  size_t instructions = 0, bit_selects = 0;
  for (const auto& function : **module) {
    for (const auto& block : function) {
      for (const auto& instruction : block) {
        ++instructions;
        bit_selects += llvm::isa<llvm::SelectInst>(instruction) && instruction.getType()->isIntegerTy(1);
      }
    }
  }
  RecordProperty("ir_instructions", instructions);
  RecordProperty("bit_selects", bit_selects);
  EXPECT_LE(instructions, 120u);
  EXPECT_EQ(bit_selects, 0u);
  ASSERT_TRUE(kernel.write_object(object.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object.string(), error)) << error;
  using Fn      = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, void*);
  const auto fn = std::bit_cast<Fn>(objects.lookup("rotated_mux_words", error));
  ASSERT_NE(fn, nullptr) << error;
  uint64_t random = 0x243f6a8885a308d3;
  for (unsigned sample = 0; sample < 64; ++sample) {
    random ^= random << 13;
    random ^= random >> 7;
    random ^= random << 17;
    for (unsigned select = 0; select < 16; ++select) {
      const auto     actual  = fn(random, select & 1, (select >> 1) & 1, (select >> 2) & 1, select >> 3, nullptr);
      const unsigned start   = 4 + select * 32;
      const uint64_t low     = std::rotl(random, static_cast<int>(17 * (start / 64)));
      const uint64_t high    = std::rotl(random, static_cast<int>(17 * (start / 64 + 1)));
      const uint64_t shifted = (low >> (start % 64)) | (high << (64 - start % 64));
      EXPECT_EQ(actual, static_cast<uint32_t>(shifted));
    }
  }
  std::filesystem::remove(bitcode);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, MuxWordAlignmentPreservesExtensionsAndNonBooleanSelectors) {
  Cgen_llvm                     kernel("mux_alignment",
                                       {
                                           {3, false},
                                           {3,  true},
                                           {3,  true}
  },
                                       true);
  const auto                    left  = kernel.resize(kernel.input(0), 7, true);
  const auto                    right = kernel.resize(kernel.input(1), 7, true);
  std::vector<Cgen_llvm::Value> lanes;
  for (unsigned bit = 49; bit-- > 0;) {
    const auto a = kernel.binary(Cgen_llvm::Binary_op::lshr, left, kernel.constant(7, bit / 7), 1, true);
    const auto b = kernel.binary(Cgen_llvm::Binary_op::lshr, right, kernel.constant(7, bit % 7), 1, true);
    lanes.push_back(kernel.mux(kernel.input(2), a, b, 1, true));
  }
  std::string error;
  ASSERT_TRUE(kernel.add_output(0, kernel.concat(lanes), error)) << error;
  const auto object = std::filesystem::temp_directory_path() / "livehd-mux-alignment.o";
  ASSERT_TRUE(kernel.write_object(object.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object.string(), error)) << error;
  using Fn      = uint64_t (*)(uint64_t, uint64_t, uint64_t, void*);
  const auto fn = std::bit_cast<Fn>(objects.lookup("mux_alignment", error));
  ASSERT_NE(fn, nullptr) << error;
  for (unsigned a = 0; a < 8; ++a) {
    for (unsigned b = 0; b < 8; ++b) {
      for (unsigned select = 0; select < 8; ++select) {
        const unsigned extended_a = a & 4 ? a | 0x78 : a;
        uint64_t       expected   = 0;
        for (unsigned bit = 0; bit < 49; ++bit) {
          const unsigned value       = select ? b : extended_a;
          const unsigned source_bit  = select ? bit % 7 : bit / 7;
          expected                  |= uint64_t{(value >> source_bit) & 1} << bit;
        }
        EXPECT_EQ(fn(a, b, select, nullptr), expected);
      }
    }
  }
  std::filesystem::remove(object);
}

TEST(CgenLlvm, SharedCodePreservesBindingsAndIndependentState) {
  const auto make = [](std::string_view name, uint64_t increment, size_t input_word) {
    Cgen_llvm   kernel(name, Cgen_llvm::State_layout{3, {{input_word, 64, true}}});
    std::string error;
    const auto  sum = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.constant(64, increment), 64, true);
    EXPECT_TRUE(kernel.add_state_output(2, 2, sum, {}, error)) << error;
    return kernel;
  };
  auto        first               = make("shared_first", 1, 0);
  auto        second              = make("shared_second", 1, 0);
  auto        different_operation = make("shared_first", 2, 0);
  auto        different_binding   = make("shared_first", 1, 1);
  std::string error;
  const auto  key = first.sharing_key(error);
  ASSERT_FALSE(key.empty()) << error;
  EXPECT_EQ(second.sharing_key(error), key);
  EXPECT_NE(different_operation.sharing_key(error), key);
  EXPECT_NE(different_binding.sharing_key(error), key);
  EXPECT_EQ(first.sharing_key(error), key);
  const auto path = std::filesystem::temp_directory_path() / "livehd-shared-code.o";
  ASSERT_TRUE(first.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  const auto fn = objects.lookup("shared_first", error);
  ASSERT_NE(fn, nullptr) << error;
  uint64_t a[] = {10, 0, 0};
  uint64_t b[] = {20, 0, 0};
  fn(a, nullptr);
  EXPECT_EQ(a[2], 11u);
  EXPECT_EQ(b[2], 0u);
  fn(b, nullptr);
  EXPECT_EQ(a[2], 11u);
  EXPECT_EQ(b[2], 21u);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, CachedObjectsValidateInputsAndObjectBytes) {
  const auto dir = std::filesystem::temp_directory_path() / "livehd-native-object-cache";
  std::filesystem::create_directories(dir);
  const auto object = (dir / "color.o").string();
  const auto cache  = (dir / "color.key").string();
  const auto emit   = [&](uint64_t increment, bool reuse, bool expected_hit) {
    Cgen_llvm::State_layout layout{2, {{0, 64, true}}};
    Cgen_llvm               kernel("cached_add", layout);
    std::string             error;
    const auto sum = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.constant(64, increment), 64, true);
    ASSERT_TRUE(kernel.add_state_output(1, 1, sum, {}, error)) << error;
    bool hit = false;
    ASSERT_TRUE(kernel.write_object(object, error, false, reuse ? cache : "", &hit)) << error;
    EXPECT_EQ(hit, expected_hit);
    livehd::sim::Native_objects objects;
    ASSERT_TRUE(objects.load(object, error)) << error;
    auto* address = objects.lookup("cached_add", error);
    ASSERT_NE(address, nullptr) << error;
    uint64_t state[] = {100, 0};
    address(state, nullptr);
    EXPECT_EQ(state[1], 100 + increment);
  };
  std::filesystem::remove(cache);
  emit(1, true, false);
  const auto written = std::filesystem::last_write_time(object);
  emit(1, true, true);
  EXPECT_EQ(std::filesystem::last_write_time(object), written);
  emit(2, true, false);
  emit(2, true, true);
  {
    std::ofstream output(object);
    output << "damaged object";
  }
  emit(2, true, false);
  {
    std::ofstream output(cache);
    output << "truncated key";
  }
  emit(2, true, false);
  emit(2, false, false);
  std::filesystem::remove(object);
  emit(2, true, false);
  std::filesystem::remove_all(dir);
}

TEST(CgenLlvm, DynamicSingleBitExtractionUsesOneSourceWord) {
  Cgen_llvm   kernel("extract_bit",
                     Cgen_llvm::State_layout{
                         7,
                         {{0, 256, true}, {4, 64, true}}
  });
  std::string error;
  const auto  bit = kernel.dynamic_extract(kernel.input(0), kernel.input(1), 1, 64, true);
  ASSERT_TRUE(kernel.add_state_output(5, 5, bit, {}, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-dynamic-bit.bc";
  ASSERT_TRUE(kernel.write_bitcode(path.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  // Exactly one source-word load plus the index load; no adjacent-word load.
  size_t loads = 0;
  for (const auto& block : *(*module)->getFunction("extract_bit")) {
    for (const auto& instruction : block) {
      loads += llvm::isa<llvm::LoadInst>(instruction);
    }
  }
  EXPECT_EQ(loads, 2u);
  const auto object = path.string() + ".o";
  ASSERT_TRUE(kernel.write_object(object, error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object, error)) << error;
  const auto fn = objects.lookup("extract_bit", error);
  ASSERT_NE(fn, nullptr) << error;
  for (uint64_t index = 0; index < 320; ++index) {
    uint64_t   state[]  = {0x8000000000000001, 0xaaaaaaaaaaaaaaaa, 0x5555555555555555, 0xfedcba9876543210, index, 0, 0};
    const auto expected = index < 256 ? ((state[index / 64] >> (index % 64)) & 1) : 0;
    fn(state, nullptr);
    EXPECT_EQ(state[5], expected) << index;
  }
  std::filesystem::remove(path);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, AlignedDynamicLanesUseOneLoadAndPreserveBounds) {
  const auto dir = std::filesystem::temp_directory_path();
  for (uint32_t width : {8u, 16u, 32u, 64u}) {
    Cgen_llvm   kernel("aligned_lane",
                       Cgen_llvm::State_layout{
                           6,
                           {{0, 256, true}, {4, 64, true}}
    });
    const auto  offset = kernel.binary(Cgen_llvm::Binary_op::mul, kernel.input(1), kernel.constant(64, width), 64, true);
    const auto  lane   = kernel.dynamic_extract(kernel.input(0), offset, width, 64, true);
    std::string error;
    ASSERT_TRUE(kernel.add_state_output(5, 5, lane, {}, error)) << error;
    const auto path = dir / ("livehd-aligned-lane-" + std::to_string(width) + ".bc");
    ASSERT_TRUE(kernel.write_bitcode(path.string(), error, false)) << error;
    auto buffer = llvm::MemoryBuffer::getFile(path.string());
    ASSERT_TRUE(buffer);
    llvm::LLVMContext context;
    auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
    ASSERT_TRUE(module);
    size_t loads = 0;
    for (const auto& block : *(*module)->getFunction("aligned_lane")) {
      for (const auto& instruction : block) {
        loads += llvm::isa<llvm::LoadInst>(instruction);
      }
    }
    EXPECT_EQ(loads, 2u);  // index plus selected lane, without an adjacent-word read
    const auto object = path.string() + ".o";
    ASSERT_TRUE(kernel.write_object(object, error, false)) << error;
    livehd::sim::Native_objects objects;
    ASSERT_TRUE(objects.load(object, error)) << error;
    const auto fn = objects.lookup("aligned_lane", error);
    ASSERT_NE(fn, nullptr) << error;
    for (uint64_t index = 0; index < 320 / width; ++index) {
      uint64_t state[]  = {0x8000000000000001, 0xaaaaaaaaaaaaaaaa, 0x5555555555555555, 0xfedcba9876543210, index, 0};
      uint64_t expected = index * width < 256 ? state[index * width / 64] >> (index * width % 64) : 0;
      if (width < 64) {
        expected &= (uint64_t{1} << width) - 1;
      }
      fn(state, nullptr);
      EXPECT_EQ(state[5], expected) << width << ":" << index;
    }
    std::filesystem::remove(path);
    std::filesystem::remove(object);
  }
}

TEST(CgenLlvm, OutputPublicationPreservesIndexedLayoutAndChangeBits) {
  for (const bool scalar : {false, true}) {
    Cgen_llvm   kernel("publish_outputs",
                       {
                           {32, true}
    },
                       scalar);
    std::string error;
    // Deliberately publish in a different order from the external ABI.
    ASSERT_TRUE(
        kernel.add_output(2, kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.constant(32, 7), 32, true), error));
    ASSERT_TRUE(kernel.add_output(0, kernel.resize(kernel.input(0), 8, true), error));
    const auto quotient = kernel.binary(Cgen_llvm::Binary_op::div,
                                        kernel.constant(32, 65535),
                                        kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.constant(32, 1), 32, true),
                                        16,
                                        true);
    ASSERT_TRUE(kernel.add_output(1, quotient, error));
    const auto path = std::filesystem::temp_directory_path() / (scalar ? "livehd-publish-scalar.o" : "livehd-publish-packed.o");
    ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
    livehd::sim::Native_objects objects;
    ASSERT_TRUE(objects.load(path.string(), error)) << error;
    const auto address = objects.lookup("publish_outputs", error);
    ASSERT_NE(address, nullptr) << error;
    using Scalar = uint64_t (*)(uint64_t, void*);
    using Packed = void (*)(const uint64_t*, uint64_t*, uint64_t*, void*);
    // The packed ABI shares words among narrow values: 8 + 16 + 32 bits fit one word.
    const std::vector<uint32_t> widths{8, 16, 32};
    size_t                      words      = 0;
    const auto                  fields     = Cgen_llvm::packed_layout(widths, &words);
    uint64_t                    outputs[3] = {0, 0, 0};
    const auto field = [&](size_t i) { return (outputs[fields[i].word] >> fields[i].bit) & ((uint64_t{1} << widths[i]) - 1); };
    for (uint64_t input = 0; input < 512; ++input) {
      const uint64_t expected[] = {input & 255, 65535 / (input + 1), input + 7};
      if (scalar) {
        EXPECT_EQ(std::bit_cast<Scalar>(address)(input, nullptr), expected[0] | (expected[1] << 8) | (expected[2] << 24));
      } else {
        uint64_t changed = ~uint64_t{0}, expected_changes = 0;
        for (size_t i = 0; i < 3; ++i) {
          expected_changes |= uint64_t{field(i) != expected[i]} << i;
        }
        std::bit_cast<Packed>(address)(&input, outputs, &changed, nullptr);
        EXPECT_EQ(changed, expected_changes);
        for (size_t i = 0; i < 3; ++i) {
          EXPECT_EQ(field(i), expected[i]);
        }
      }
    }
    std::filesystem::remove(path);
  }
}

TEST(CgenLlvm, ComputedExtractionScratchIsLocalToTheLoopFrame) {
  Cgen_llvm   kernel("extract_after_shift",
                     {
                         {4097, true},
                         {  32, true},
                         {  32, true}
  });
  std::string error;
  // The packed shift leaves the insertion point in a non-entry block.
  // Extracting from that computed value must not allocate each iteration.
  const auto  shifted = kernel.binary(Cgen_llvm::Binary_op::lshr, kernel.input(0), kernel.input(1), 130, true);
  const auto  lane    = kernel.dynamic_extract(shifted, kernel.constant(32, 65), 8, 32, true);
  const auto  sum     = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(2), lane, 32, true);
  ASSERT_TRUE(kernel.add_output(0, sum, error)) << error;
  Cgen_llvm::Loop_layout layout;
  layout.inputs = {
      {4097, true},
      {  32, true},
      {  32, true}
  };
  layout.bindings = {
      {0, 0},
      {1, 0},
      {2, 0}
  };
  layout.index   = 1;
  layout.carries = {
      {2, 0}
  };
  ASSERT_TRUE(kernel.add_loop("extract_loop", layout, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-local-extraction.bc";
  ASSERT_TRUE(kernel.write_bitcode(path.string(), error)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  ASSERT_FALSE(llvm::verifyModule(**module, &llvm::errs()));
  const auto* loop_ir = (*module)->getFunction("extract_loop");
  ASSERT_NE(loop_ir, nullptr);
  for (const auto& block : *loop_ir) {
    for (const auto& instruction : block) {
      if (const auto* allocation = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
        EXPECT_TRUE(allocation->isStaticAlloca());
      }
      if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        const auto* callee = call->getCalledFunction();
        ASSERT_NE(callee, nullptr);
        EXPECT_TRUE(callee->isIntrinsic());
        EXPECT_NE(callee->getIntrinsicID(), llvm::Intrinsic::stacksave);
        EXPECT_NE(callee->getIntrinsicID(), llvm::Intrinsic::stackrestore);
      }
    }
  }
  const auto object = path.string() + ".o";
  ASSERT_TRUE(kernel.write_object(object, error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object, error)) << error;
  using Loop      = void (*)(const uint64_t*, uint64_t*, uint64_t, int64_t, int64_t);
  const auto loop = std::bit_cast<Loop>(objects.lookup("extract_loop", error));
  ASSERT_NE(loop, nullptr) << error;
  std::vector<uint64_t> inputs(67);
  for (size_t word = 0; word < 64; ++word) {
    inputs[word] = 0x123456789abcdef0ULL ^ (word * 0x87654321ULL);
  }
  inputs[64] = 1;
  inputs[66] = 123;
  for (uint64_t trips : {0, 1, 257, 5000}) {
    uint64_t output = 0;
    loop(inputs.data(), &output, trips, 0, 1);
    uint32_t expected = 123;
    for (uint64_t index = 0; index < trips; ++index) {
      for (unsigned bit = 0; bit < 8; ++bit) {
        const auto position = index + 65 + bit;
        if (position < 4097) {
          expected += ((inputs[position / 64] >> (position % 64)) & 1) << bit;
        }
      }
    }
    EXPECT_EQ(output, expected) << trips;
  }
  std::filesystem::remove(path);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, WideVariableShiftsCompileAsPackedLoops) {
  for (const uint32_t width : {4096u, 4097u, 131064u}) {
    Cgen_llvm   kernel("variable_shift",
                       {
                           {width, false},
                           {   17,  true}
    });
    std::string error;
    size_t      output = 0;
    for (const auto op : {Cgen_llvm::Binary_op::shl, Cgen_llvm::Binary_op::lshr, Cgen_llvm::Binary_op::ashr}) {
      const auto result_width = op == Cgen_llvm::Binary_op::shl ? width : 64u;
      const auto shifted      = kernel.binary(op, kernel.input(0), kernel.input(1), result_width, false);
      EXPECT_EQ(shifted.width, result_width);
      ASSERT_TRUE(kernel.add_output(output++, shifted, error)) << error;
      const auto constant = kernel.binary(op, kernel.input(0), kernel.constant(17, 4, true), result_width, false);
      EXPECT_EQ(constant.width, result_width);
    }
    EXPECT_EQ(kernel.dynamic_extract(kernel.input(0), kernel.input(1), 64, 64, true).width, 64u);
    if (width == 131064) {
      const auto path = std::filesystem::temp_directory_path() / "livehd-cgen-wide-variable-shift.bc";
      ASSERT_TRUE(kernel.write_bitcode(path.string(), error, false)) << error;
      const auto native = path.string() + ".o";
      ASSERT_TRUE(Cgen_llvm::link_bitcode_object(path.string(), {}, native, error)) << error;
      livehd::sim::Native_objects objects;
      ASSERT_TRUE(objects.load(native, error)) << error;
      using Packed     = void (*)(const uint64_t*, uint64_t*, uint64_t*, void*);
      const auto shift = std::bit_cast<Packed>(objects.lookup("variable_shift", error));
      ASSERT_NE(shift, nullptr) << error;
      const size_t          words = (width + 63) / 64;
      std::vector<uint64_t> inputs(words + 1, 0x123456789abcdef0ULL), outputs(words + 2);
      // Set the unused input padding opposite to the sign. Both right shifts
      // must recover the declared top bit even when a lane straddles the end.
      const auto            sign = uint64_t{1} << ((width - 1) % 64);
      for (const uint64_t top : {sign, ~(sign | (sign - 1))}) {
        inputs[words - 1] = top;
        const llvm::APInt source(width, llvm::ArrayRef<uint64_t>(inputs.data(), words));
        for (const auto count : {0u, 63u, width - 64, width - 1, width, width + 1}) {
          inputs[words] = count;
          shift(inputs.data(), outputs.data(), nullptr, nullptr);
          const auto amount = std::min(count, width);
          EXPECT_EQ(llvm::APInt(width, llvm::ArrayRef<uint64_t>(outputs.data(), words)), source.shl(amount));
          EXPECT_EQ(outputs[words], source.lshr(amount).getLoBits(64).getZExtValue());
          EXPECT_EQ(outputs[words + 1], source.ashr(amount).getLoBits(64).getZExtValue());
        }
      }
      std::filesystem::remove(native);
      std::filesystem::remove(path);
    }
  }
}

TEST(CgenLlvm, WideShiftKnownBits) {
  constexpr unsigned bits = 131064;
  llvm::KnownBits    lhs(bits);
  llvm::KnownBits    rhs(bits);
  lhs.Zero          = llvm::APInt::getHighBitsSet(bits, bits - 64);
  rhs.Zero          = llvm::APInt::getHighBitsSet(bits, bits - 16);
  const auto result = llvm::KnownBits::shl(lhs, rhs, true, true);
  EXPECT_EQ(result.Zero, llvm::APInt::getHighBitsSet(bits, bits - 64 - 65535));
  EXPECT_TRUE(result.One.isZero());

  lhs.One  = llvm::APInt(bits, 1);
  lhs.Zero = ~lhs.One;
  rhs.Zero.setAllBits();
  rhs.Zero.clearBit(0);
  rhs.Zero.clearBit(15);
  llvm::APInt possible(bits, 0);
  possible.setBit(1);
  possible.setBit(32768);
  possible.setBit(32769);
  const auto nonzero = llvm::KnownBits::shl(lhs, rhs, true, true, true);
  EXPECT_EQ(nonzero.Zero, ~possible);
  EXPECT_TRUE(nonzero.One.isZero());
}

TEST(CgenLlvm, WideShiftKnownBitsWithPoisonConstraints) {
  constexpr unsigned bits = 131064;
  llvm::KnownBits    lhs(bits);
  llvm::KnownBits    rhs(bits);
  lhs.Zero.setBit(0);
  rhs.Zero                  = llvm::APInt::getHighBitsSet(bits, bits - 16);
  const auto signed_unknown = llvm::KnownBits::shl(lhs, rhs, false, true);
  EXPECT_EQ(signed_unknown.Zero, llvm::APInt(bits, 1));
  EXPECT_TRUE(signed_unknown.One.isZero());

  lhs.One.setSignBit();
  const auto negative = llvm::KnownBits::shl(lhs, rhs, false, true, true);
  EXPECT_EQ(negative.Zero, llvm::APInt::getLowBitsSet(bits, 2));
  EXPECT_EQ(negative.One, llvm::APInt::getSignMask(bits));

  lhs.One            = llvm::APInt(bits, 1);
  lhs.Zero           = ~lhs.One;
  rhs.Zero           = llvm::APInt::getHighBitsSet(bits, bits - 17);
  const auto bounded = llvm::KnownBits::shl(lhs, rhs, false, false);
  EXPECT_TRUE(bounded.isUnknown());
}

TEST(CgenLlvm, ShiftKnownBitsMatchConcreteValues) {
  struct Case {
    llvm::KnownBits       known;
    std::vector<unsigned> values;
  };
  for (unsigned bits = 1; bits <= 5; ++bits) {
    const unsigned limit    = 1u << bits;
    unsigned       patterns = 1;
    for (unsigned i = 0; i < bits; ++i) {
      patterns *= 3;
    }
    std::vector<Case> cases;
    for (unsigned code = 0; code < patterns; ++code) {
      Case     sample{llvm::KnownBits(bits), {}};
      unsigned digits = code;
      for (unsigned bit = 0; bit < bits; ++bit, digits /= 3) {
        if (digits % 3 == 1) {
          sample.known.Zero.setBit(bit);
        } else if (digits % 3 == 2) {
          sample.known.One.setBit(bit);
        }
      }
      for (unsigned value = 0; value < limit; ++value) {
        if ((value & sample.known.Zero.getZExtValue()) == 0
            && (value & sample.known.One.getZExtValue()) == sample.known.One.getZExtValue()) {
          sample.values.push_back(value);
        }
      }
      cases.push_back(std::move(sample));
    }
    for (const auto& lhs : cases) {
      for (const auto& rhs : cases) {
        for (unsigned flags = 0; flags < 8; ++flags) {
          const bool nuw        = (flags & 1) != 0;
          const bool nsw        = (flags & 2) != 0;
          const bool nonzero    = (flags & 4) != 0;
          unsigned   may_be_one = 0;
          unsigned   always_one = limit - 1;
          bool       defined    = false;
          for (unsigned value : lhs.values) {
            for (unsigned amount : rhs.values) {
              if (amount >= bits || (nonzero && amount == 0)) {
                continue;
              }
              const unsigned shifted = value << amount;
              const int      signed_value
                  = value >= limit / 2 ? static_cast<int>(value) - static_cast<int>(limit) : static_cast<int>(value);
              const int signed_shifted = signed_value * static_cast<int>(1u << amount);
              if ((nuw && shifted >= limit)
                  || (nsw && (signed_shifted < -static_cast<int>(limit / 2) || signed_shifted >= static_cast<int>(limit / 2)))) {
                continue;
              }
              defined     = true;
              may_be_one |= shifted & (limit - 1);
              always_one &= shifted & (limit - 1);
            }
          }
          const auto result = llvm::KnownBits::shl(lhs.known, rhs.known, nuw, nsw, nonzero);
          if (!defined) {
            continue;
          }
          ASSERT_EQ(result.Zero.getZExtValue() & may_be_one, 0u) << bits << " bits, flags=" << flags;
          ASSERT_EQ(result.One.getZExtValue() & ~always_one, 0u) << bits << " bits, flags=" << flags;
          if (!nuw && !nsw && !lhs.known.isUnknown() && rhs.values.back() < bits) {
            ASSERT_EQ(result.Zero.getZExtValue(), (~may_be_one & (limit - 1)));
            ASSERT_EQ(result.One.getZExtValue(), always_one);
          }
        }
      }
    }
  }
}

TEST(CgenLlvm, LinksWideBitTestCounts) {
  llvm::LLVMContext context;
  llvm::Module      host("wide_bit_test_counts", context);
  llvm::IRBuilder<> builder(context);
  auto*             word     = builder.getInt64Ty();
  auto*             function = llvm::Function::Create(llvm::FunctionType::get(word, {word, builder.getPtrTy()}, false),
                                                      llvm::GlobalValue::ExternalLinkage,
                                                      "narrow_bt_count",
                                                      host);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", function));
  auto* value = function->getArg(0);
  auto* count = builder.CreateAnd(value, builder.getInt64(3));
  // Keep the masked count shared. X86 can narrow the bit-test source to i32
  // while its count remains i64, including after inlining a color kernel.
  builder.CreateStore(count, function->getArg(1));
  auto* fshr    = llvm::Intrinsic::getOrInsertDeclaration(&host, llvm::Intrinsic::fshr, {word});
  auto* shifted = builder.CreateCall(fshr, {builder.getInt64(0), value, count});
  auto* bit     = builder.CreateTrunc(shifted, builder.getInt1Ty());
  builder.CreateRet(builder.CreateSelect(bit, value, builder.getInt64(0)));

  const auto      base    = std::filesystem::temp_directory_path() / "livehd-cgen-wide-bit-test";
  const auto      bitcode = base.string() + ".bc";
  const auto      object  = base.string() + ".o";
  std::error_code io_error;
  {
    llvm::raw_fd_ostream output(bitcode, io_error);
    ASSERT_FALSE(io_error) << io_error.message();
    llvm::WriteBitcodeToFile(host, output);
  }
  std::string error;
  ASSERT_TRUE(Cgen_llvm::link_bitcode_object(bitcode, {}, object, error)) << error;
  auto native = llvm::MemoryBuffer::getFile(object);
  ASSERT_TRUE(native);
  EXPECT_TRUE((*native)->getBuffer().contains("narrow_bt_count"));
  std::filesystem::remove(bitcode);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, EmitsBitcode) {
  Cgen_llvm   llvm("lhd_llvm_add",
                   {
                       {8, true},
                       {8, true}
  });
  auto        sum = llvm.binary(Cgen_llvm::Binary_op::add, llvm.input(0), llvm.input(1), 9, true);
  std::string error;
  ASSERT_TRUE(llvm.add_output(0, sum, error)) << error;

  const auto path = std::filesystem::temp_directory_path() / "livehd-cgen-llvm-test.bc";
  ASSERT_TRUE(llvm.write_bitcode(path.string(), error)) << error;
  EXPECT_TRUE(std::filesystem::is_regular_file(path));
  EXPECT_GT(std::filesystem::file_size(path), 0u);
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  const auto* function = (*module)->getFunction("lhd_llvm_add");
  ASSERT_NE(function, nullptr);
  EXPECT_FALSE(function->hasFnAttribute(llvm::Attribute::OptimizeForSize));
  EXPECT_FALSE(function->hasFnAttribute(llvm::Attribute::MinSize));  // Native circuits optimize for speed.
  std::filesystem::remove(path);
}

TEST(CgenLlvm, VerifiesArbitraryWidthOperations) {
  Cgen_llvm llvm("lhd_llvm_wide",
                 {
                     {130,  true},
                     { 97, false},
                     {  9,  true}
  });
  auto      wide         = llvm.binary(Cgen_llvm::Binary_op::add, llvm.input(0), llvm.input(1), 131, true);
  auto      shift_amount = llvm.resize(llvm.input(2), 131, true);
  wide                   = llvm.binary(Cgen_llvm::Binary_op::shl, wide, shift_amount, 131, true);
  wide                   = llvm.bitfield_insert(wide, llvm.input(1), 65, 113, 131, true);
  auto signed_wide       = llvm.sign_extend_from(wide, 96, 131, false);
  auto any               = llvm.reduce_or(signed_wide, 1, true);
  auto selected          = llvm.indexed_mux(llvm.input(2), {wide, signed_wide, llvm.input(0)}, 131, true);
  auto table             = llvm.constant(8, 0b10110100, true);
  auto address           = llvm.resize(llvm.input(2), 3, true);
  auto lut               = llvm.lut(table, address, 1, true);

  std::string error;
  ASSERT_TRUE(llvm.add_output(0, selected, error)) << error;
  ASSERT_TRUE(llvm.add_output(1, any, error)) << error;
  ASSERT_TRUE(llvm.add_output(2, lut, error)) << error;

  const auto path = std::filesystem::temp_directory_path() / "livehd-cgen-llvm-wide-test.bc";
  ASSERT_TRUE(llvm.write_bitcode(path.string(), error)) << error;
  EXPECT_TRUE(std::filesystem::is_regular_file(path));
  EXPECT_GT(std::filesystem::file_size(path), 0u);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, WidePackedInputsUseConstantSizeLoads) {
  if constexpr (std::endian::native != std::endian::little) {
    GTEST_SKIP() << "wide native loads use the little-endian packed layout";
  }
  Cgen_llvm   kernel("packed_wide",
                     {
                         {     7, true},
                         {131048, true},
                         {    65, true}
  });
  std::string error;
  ASSERT_TRUE(kernel.add_output(0, kernel.input(1), error)) << error;
  ASSERT_TRUE(kernel.add_output(1, kernel.input(2), error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-cgen-packed-wide.bc";
  ASSERT_TRUE(kernel.write_bitcode(path.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  const auto* function = (*module)->getFunction("packed_wide");
  ASSERT_NE(function, nullptr);
  unsigned input_loads = 0;
  for (const auto& block : *function) {
    for (const auto& instruction : block) {
      const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (!load) {
        continue;
      }
      const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand());
      if (!gep || gep->getPointerOperand() != function->getArg(0)) {
        continue;
      }
      llvm::APInt offset((*module)->getDataLayout().getPointerSizeInBits(), 0);
      ASSERT_TRUE(gep->accumulateConstantOffset((*module)->getDataLayout(), offset));
      ++input_loads;
      if (offset.getZExtValue() == 8) {
        EXPECT_EQ(load->getType()->getIntegerBitWidth(), 131048u);
      } else {
        EXPECT_EQ(offset.getZExtValue(), 2049u * 8);
        // A width that is not a whole number of bytes loads its whole words and
        // truncates: `load i65` over sign-extended packed words is undefined.
        EXPECT_EQ(load->getType()->getIntegerBitWidth(), 128u);
      }
      EXPECT_EQ(load->getAlign().value(), alignof(uint64_t));
    }
  }
  EXPECT_EQ(input_loads, 2u);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, DefersInputLoadsAndCastsAndMarksDisjointBuffers) {
  Cgen_llvm         kernel("late_inputs",
                           {
                               {64, true},
                               {64, true},
                               {64, true}
  });
  const auto        later = kernel.resize(kernel.input(1), 65, true);
  const auto        first = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.constant(64, 1), 64, true);
  Cgen_llvm::Memory memory;
  memory.packed_value = true;
  kernel.bind_memory("record_first", memory);
  ASSERT_TRUE(kernel.memory_apply("record_first", first));
  const auto  last = kernel.binary(Cgen_llvm::Binary_op::add, later, first, 65, true);
  std::string error;
  ASSERT_TRUE(kernel.add_output(0, last, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-cgen-late-inputs.bc";
  ASSERT_TRUE(kernel.write_bitcode(path.string(), error)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  const auto* function = (*module)->getFunction("late_inputs");
  ASSERT_NE(function, nullptr);
  for (unsigned i = 0; i < 4; ++i) {
    EXPECT_TRUE(function->hasParamAttribute(i, llvm::Attribute::NoAlias));
  }
  EXPECT_TRUE(function->hasParamAttribute(0, llvm::Attribute::ReadOnly));
  bool recorded_first = false;
  bool loaded_later   = false;
  for (const auto& block : *function) {
    for (const auto& instruction : block) {
      recorded_first   |= llvm::isa<llvm::StoreInst>(instruction);
      const auto* load  = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (!load) {
        continue;
      }
      const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand());
      if (!gep || gep->getPointerOperand() != function->getArg(0)) {
        continue;
      }
      llvm::APInt offset((*module)->getDataLayout().getPointerSizeInBits(), 0);
      if (!gep->accumulateConstantOffset((*module)->getDataLayout(), offset)) {
        continue;
      }
      EXPECT_NE(offset.getZExtValue(), 16u) << "unused input must not load";
      if (offset.getZExtValue() == 8) {
        EXPECT_TRUE(recorded_first) << "the boundary cast must not force an eager input load";
        loaded_later = true;
      }
    }
  }
  EXPECT_TRUE(loaded_later);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, EmitsIndependentNativeObjects) {
  Cgen_llvm         kernel("native_memory",
                           {
                               {32, true},
                               { 8, true},
                               { 1, true}
  });
  Cgen_llvm::Memory memory;
  memory.data    = 0;
  memory.pending = 1;
  memory.bits    = 32;
  memory.size    = 16;
  memory.writes  = 1;
  memory.forward = 1;
  kernel.bind_memory("memory", memory);
  ASSERT_TRUE(kernel.memory_stage_write("memory", kernel.input(2), kernel.input(1), kernel.input(0)));
  const auto  value = kernel.memory_read("memory", kernel.input(1), 32, true);
  std::string error;
  ASSERT_TRUE(kernel.add_output(0, value, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-cgen-native-memory.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  EXPECT_GT(std::filesystem::file_size(path), 0u);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, NativeWideCopiesAndDivisionHaveNoRuntimeDependencies) {
  for (const uint32_t width : {65u, 128u, 256u, 4097u, 131064u}) {
    Cgen_llvm   kernel("native_wide",
                       {
                           {width, true},
                           {width, true}
    });
    std::string error;
    auto        result
        = width <= 256 ? kernel.binary(Cgen_llvm::Binary_op::div, kernel.input(0), kernel.input(1), width, true) : kernel.input(0);
    ASSERT_TRUE(kernel.add_output(0, result, error)) << error;
    const auto path = std::filesystem::temp_directory_path() / "livehd-cgen-native-wide.o";
    ASSERT_TRUE(kernel.write_object(path.string(), error, false)) << width << ": " << error;
    std::filesystem::remove(path);
  }
}

TEST(CgenLlvm, PackedLayoutSharesWordsAmongNarrowValues) {
  size_t     words  = 0;
  const auto fields = Cgen_llvm::packed_layout({1, 1, 62, 3, 70, 1, 64, 64}, &words);
  ASSERT_EQ(fields.size(), 8u);
  const std::vector<std::tuple<size_t, uint32_t, bool>> expected{
      {0, 0, false}, // 1 bit
      {0, 1, false}, // 1 bit
      {0, 2, false}, // 62 bits fill word 0
      {1, 0,  true}, // 3 bits, alone before the wide value
      {2, 0,  true}, // 70 bits: two whole words
      {4, 0,  true}, // 1 bit, alone before a word that does not fit
      {5, 0,  true}, // 64 bits
      {6, 0,  true}, // 64 bits
  };
  for (size_t i = 0; i < fields.size(); ++i) {
    EXPECT_EQ(fields[i].word, std::get<0>(expected[i])) << i;
    EXPECT_EQ(fields[i].bit, std::get<1>(expected[i])) << i;
    EXPECT_EQ(fields[i].alone, std::get<2>(expected[i])) << i;
  }
  EXPECT_EQ(words, 7u);
}

// Sixty-four 1-bit inputs and outputs cross as ONE word each way. The kernel
// publishes outputs in a different order than their index, and the changed
// bits still name each output.
// A reset input speculated inactive (speculate_input): the kernel dispatches
// to a reset-free copy while reset holds its inactive value, and to the
// kernel as built otherwise. Both must compute the same function.
TEST(CgenLlvm, SpeculatedResetKeepsBothPaths) {
  Cgen_llvm  kernel("reset_free",
                    {
                        { 1, true},
                        {32, true},
                        {32, true}
  });
  const auto reset = kernel.input(0);
  const auto sum   = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(1), kernel.input(2), 32, true);
  const auto next  = kernel.mux(reset, sum, kernel.constant(32, 5), 32, true);  // reset ? 5 : a + b
  EXPECT_TRUE(kernel.speculate_input(reset, 0));
  EXPECT_FALSE(kernel.speculate_input(kernel.input(1), uint64_t{1} << 40));  // does not fit 32 bits
  std::string error;
  ASSERT_TRUE(kernel.add_output(0, next, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-reset-free.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  const auto address = objects.lookup("reset_free", error);
  ASSERT_NE(address, nullptr) << error;
  using Packed = void (*)(const uint64_t*, uint64_t*, uint64_t*, void*);
  for (uint64_t r = 0; r < 2; ++r) {
    const uint64_t        a = 0x12345678 + r, b = 0x0fedcba9;
    uint64_t              out[1]{0};
    uint64_t              changed[1]{0};
    // Inputs pack as fields: reset (1 bit) and the two 32-bit values.
    std::vector<uint64_t> packed(4, 0);
    const auto            layout = Cgen_llvm::packed_layout({1, 32, 32});
    const uint64_t        values[3]{r, a, b};
    for (size_t i = 0; i < 3; ++i) {
      packed[layout[i].word] |= values[i] << layout[i].bit;
    }
    std::bit_cast<Packed>(address)(packed.data(), out, changed, nullptr);
    EXPECT_EQ(out[0] & 0xffffffffu, r != 0 ? 5u : ((a + b) & 0xffffffffu)) << r;
  }
  std::filesystem::remove(path);
}

TEST(CgenLlvm, PackedOneBitValuesShareWords) {
  std::vector<std::pair<uint32_t, bool>> inputs(65, {1, true});
  inputs.back() = {7, true};  // a narrow value that starts the second word
  Cgen_llvm   kernel("bits_share_words", inputs);
  std::string error;
  for (size_t i = 0; i < 64; ++i) {
    // out[i] = in[i] ^ in[(i + 1) % 64], published in reverse.
    const size_t o = 63 - i;
    ASSERT_TRUE(
        kernel.add_output(o,
                          kernel.binary(Cgen_llvm::Binary_op::bit_xor, kernel.input(o), kernel.input((o + 1) % 64), 1, true),
                          error))
        << error;
  }
  ASSERT_TRUE(
      kernel.add_output(64, kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(64), kernel.constant(7, 1), 7, true), error))
      << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-packed-bits.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  const auto address = objects.lookup("bits_share_words", error);
  ASSERT_NE(address, nullptr) << error;
  using Packed        = void (*)(const uint64_t*, uint64_t*, uint64_t*, void*);
  uint64_t outputs[2] = {0, 0};
  uint64_t state      = 0x9e3779b97f4a7c15ull;
  for (int trial = 0; trial < 200; ++trial) {
    state                   ^= state << 13;
    state                   ^= state >> 7;
    state                   ^= state << 17;
    const uint64_t in[2]     = {state, (state >> 3) & 127};
    const uint64_t expected  = in[0] ^ ((in[0] >> 1) | (in[0] << 63));
    const uint64_t next7     = (in[1] + 1) & 127;
    uint64_t       changed[2]{~uint64_t{0}, ~uint64_t{0}};
    const uint64_t moved  = outputs[0] ^ expected;
    const bool     moved7 = outputs[1] != next7;
    std::bit_cast<Packed>(address)(in, outputs, changed, nullptr);
    EXPECT_EQ(outputs[0], expected);
    EXPECT_EQ(outputs[1], next7);
    EXPECT_EQ(changed[0], moved);
    EXPECT_EQ(changed[1], uint64_t{moved7});
  }
  std::filesystem::remove(path);
}

// Direct storage: a kernel reads and writes simulator Slop objects (int64
// tag, then value words) through its owner table, with no packed transport.
// The in-place output rewrites the object input 0 reads, which is loaded
// before that store, so later reads still see the old value; every storage
// output reports whether its words moved in its changed bit.
TEST(CgenLlvm, StorageInputsAndOutputsUseSlopObjectsDirectly) {
  struct Obj {
    int64_t  tag;
    uint64_t words[2];
  };
  Cgen_llvm                kernel("storage_direct",
                                  {
                                      { 8, true},
                                      {32, true}
  });
  std::string              error;
  const Cgen_llvm::Storage reg{0, 8, true};    // Slop_u<8>: read, then rewritten in place
  const Cgen_llvm::Storage slot{1, 8, true};   // Slop_u<8> color slot
  const Cgen_llvm::Storage sreg{2, 8, false};  // Slop<8>: sign-extended words
  const Cgen_llvm::Storage din{3, 8, true};    // a pending write compared against its own Q
  const Cgen_llvm::Storage q{4, 8, true};
  ASSERT_TRUE(kernel.bind_storage_input(0, reg, error)) << error;
  EXPECT_TRUE(kernel.is_storage_input(0));
  EXPECT_FALSE(kernel.is_storage_input(1));
  const auto in0 = kernel.input(0);
  const auto in1 = kernel.input(1);
  ASSERT_TRUE(kernel.add_storage_output(0,
                                        kernel.binary(Cgen_llvm::Binary_op::add, in0, kernel.constant(8, 1), 8, true),
                                        slot,
                                        std::nullopt,
                                        error))
      << error;
  ASSERT_TRUE(kernel.add_storage_output(1,
                                        kernel.binary(Cgen_llvm::Binary_op::bit_xor, in0, kernel.constant(8, 0xFF), 8, true),
                                        reg,
                                        std::nullopt,
                                        error))
      << error;
  ASSERT_TRUE(kernel.add_output(2, kernel.binary(Cgen_llvm::Binary_op::add, in1, kernel.resize(in0, 32, true), 32, true), error))
      << error;
  ASSERT_TRUE(kernel.add_storage_output(3, kernel.constant(8, 0x80), sreg, std::nullopt, error)) << error;
  ASSERT_TRUE(kernel.add_storage_output(4, in0, din, q, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-storage-direct.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  const auto address = objects.lookup("storage_direct", error);
  ASSERT_NE(address, nullptr) << error;
  using Packed = void (*)(const uint64_t*, uint64_t*, uint64_t*, void*);
  Obj r{
      0,
      {0x05, 0}
  },
      sl{0, {0x06, 0}}, sr{4 /* Nil: never identical */, {0, 0}}, d{0, {0x09, 0}}, qq{0, {0x05, 0}};
  void*    table[]    = {&r, &sl, &sr, &d, &qq};
  uint64_t inputs[1]  = {1000};
  uint64_t outputs[1] = {0};
  uint64_t changed[1] = {~uint64_t{0}};
  std::bit_cast<Packed>(address)(inputs, outputs, changed, table);
  EXPECT_EQ(sl.words[0], 0x06u);            // 5 + 1, unchanged
  EXPECT_EQ(r.words[0], 0xFAu);             // 5 ^ 0xFF
  EXPECT_EQ(outputs[0], 1005u);             // packed output still reads the OLD r
  EXPECT_EQ(sr.tag, 0);                     // Integer now
  EXPECT_EQ(sr.words[0], ~uint64_t{0x7F});  // -128, sign-extended
  EXPECT_EQ(sr.words[1], 0u);               // a Slop<8> owns one word
  EXPECT_EQ(d.words[0], 0x05u);             // din = OLD r, read before r's store
  // Bit 1: r moved; bit 3: sr's words moved (0 -> -128; its Nil tag alone
  // would not count). Bit 0: the slot kept 6. Bit 4: din (5) equals its Q.
  // Bit 2: a packed output, and this object was built without track_changed.
  EXPECT_EQ(changed[0] & 0x1Fu, uint64_t{0x0A});
  std::filesystem::remove(path);
}

TEST(CgenLlvm, StateObjectsRunWithoutHostCompilationAndPreserveAliasing) {
  const auto  path = std::filesystem::temp_directory_path() / "livehd-native-state-swap.o";
  Cgen_llvm   kernel("state_swap",
                     Cgen_llvm::State_layout{
                         6,
                         {{0, 64, true}, {1, 64, true}, {2, 9, true, 60}}
  });
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(0,
                                      0,
                                      kernel.input(1),
                                      {
                                          {4, 1}
  },
                                      error))
      << error;
  ASSERT_TRUE(kernel.add_state_output(1,
                                      1,
                                      kernel.input(0),
                                      {
                                          {4, 2}
  },
                                      error))
      << error;
  ASSERT_TRUE(kernel.add_state_output(5,
                                      5,
                                      kernel.input(2),
                                      {
                                          {4, 4}
  },
                                      error))
      << error;
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  const auto fn = objects.lookup("state_swap", error);
  ASSERT_NE(fn, nullptr) << error;
  uint64_t state[] = {11, 29, uint64_t{13} << 60, 17, 8, 0};
  fn(state, nullptr);
  EXPECT_EQ(state[0], 29u);
  EXPECT_EQ(state[1], 11u);
  EXPECT_EQ(state[4], 15u);  // preserved old flags and both snapshot comparisons
  EXPECT_EQ(state[5], 285u);
  state[0] = state[1];
  state[4] = 8;
  fn(state, nullptr);
  EXPECT_EQ(state[4], 8u);  // unchanged outputs must not wake downstream work
  std::filesystem::remove(path);
}

TEST(CgenLlvm, NativeStateObjectsAndCommitsUseParallelWorkers) {
  livehd::sim::Compile_workers          workers(2);
  std::vector<std::future<std::string>> jobs;
  std::vector<std::filesystem::path>    paths;
  for (unsigned i = 0; i < 8; ++i) {
    const auto name = "native_state_" + std::to_string(i);
    paths.push_back(std::filesystem::temp_directory_path() / (name + ".o"));
    jobs.push_back(workers.submit([name, path = paths.back()] {
      Cgen_llvm   kernel(name, Cgen_llvm::State_layout{3, {{0, 64, true}}});
      auto        next = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.constant(64, 1), 64, true);
      std::string error;
      if (!kernel.add_state_output(1,
                                   0,
                                   next,
                                   {
                                       {2, 1}
      },
                                   error)
          || !kernel.write_object(path.string(), error)) {
        return error;
      }
      return std::string{};
    }));
  }
  Cgen_llvm   commit("native_commit", Cgen_llvm::State_layout{3, {}});
  std::string error;
  ASSERT_TRUE(commit.copy_state(0, 1, 1, error)) << error;
  const auto commit_path = std::filesystem::temp_directory_path() / "livehd-native-commit.o";
  ASSERT_TRUE(commit.write_object(commit_path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(commit_path.string(), error)) << error;
  auto commit_fn = objects.lookup("native_commit", error);
  ASSERT_NE(commit_fn, nullptr) << error;
  for (unsigned i = 0; i < jobs.size(); ++i) {
    ASSERT_TRUE(jobs[i].get().empty());
    ASSERT_TRUE(objects.load(paths[i].string(), error)) << error;
    auto eval_fn = objects.lookup("native_state_" + std::to_string(i), error);
    ASSERT_NE(eval_fn, nullptr) << error;
    livehd::sim::Native_instance instance(3);
    ASSERT_TRUE(instance.schedule(
        {
            {  eval_fn, 0, 0},
            {commit_fn, 2, 1}
    },
        error))
        << error;
    for (unsigned step = 0; step < 100; ++step) {
      instance.step();
      EXPECT_EQ(instance.state()[0], step + 1);
      EXPECT_EQ(instance.state()[2], 0u);
    }
    std::filesystem::remove(paths[i]);
  }
  std::filesystem::remove(commit_path);
}

TEST(CgenLlvm, NativeWideStateCommitHasNoExternalMemcpy) {
  constexpr size_t words = 2048;
  Cgen_llvm        kernel("state_commit_wide", Cgen_llvm::State_layout{2 * words, {}});
  std::string      error;
  ASSERT_TRUE(kernel.copy_state(0, words, words, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-native-wide-commit.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  auto fn = objects.lookup("state_commit_wide", error);
  ASSERT_NE(fn, nullptr) << error;
  std::vector<uint64_t> state(2 * words);
  for (size_t i = 0; i < words; ++i) {
    state[words + i] = i * 13 + 1;
  }
  fn(state.data(), nullptr);
  for (size_t i = 0; i < words; ++i) {
    EXPECT_EQ(state[i], state[words + i]);
  }
  std::filesystem::remove(path);
}

TEST(CgenLlvm, NarrowSpillsUseDisjointBytesAndTrackChanges) {
  if constexpr (std::endian::native != std::endian::little) {
    return;
  }
  Cgen_llvm   kernel("spill_bytes",
                     Cgen_llvm::State_layout{
                         2,
                         {{0, 7, true, 0}, {0, 7, true, 8}}
  });
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(0,
                                      0,
                                      kernel.input(0),
                                      {
                                          {1, 1}
  },
                                      error,
                                      1))
      << error;
  ASSERT_TRUE(kernel.add_state_output(0,
                                      0,
                                      kernel.input(1),
                                      {
                                          {1, 2}
  },
                                      error,
                                      0))
      << error;
  ASSERT_TRUE(kernel.add_state_output(0,
                                      0,
                                      kernel.constant(13, 0x1337),
                                      {
                                          {1, 4}
  },
                                      error,
                                      2))
      << error;
  ASSERT_TRUE(kernel.add_state_output(0,
                                      0,
                                      kernel.constant(23, 0x456789),
                                      {
                                          {1, 8}
  },
                                      error,
                                      4))
      << error;
  EXPECT_FALSE(kernel.add_state_output(0, 0, kernel.constant(13, 0), {}, error, 1));
  auto path = std::filesystem::temp_directory_path() / "livehd-spill-bytes.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  auto fn = objects.lookup("spill_bytes", error);
  ASSERT_NE(fn, nullptr) << error;
  uint64_t state[] = {0x5a34, 0};
  fn(state, nullptr);
  EXPECT_EQ(state[0], 0x4567891337345aULL);
  EXPECT_EQ(state[1], 15u);
  state[1] = 0;
  fn(state, nullptr);
  EXPECT_EQ(state[0], 0x45678913375a34ULL);
  EXPECT_EQ(state[1], 3u);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, NativeStateRejectsInvalidSpans) {
  std::string error;
  Cgen_llvm   kernel("bad_state", Cgen_llvm::State_layout{4, {{0, 64, true}}});
  EXPECT_FALSE(kernel.add_state_output(4, 0, kernel.input(0), {}, error));
  EXPECT_FALSE(kernel.add_state_output(0, 4, kernel.input(0), {}, error));
  EXPECT_FALSE(kernel.add_state_output(0,
                                       0,
                                       kernel.input(0),
                                       {
                                           {4, 1}
  },
                                       error));
  EXPECT_FALSE(kernel.copy_state(0, 1, 2, error));
  EXPECT_FALSE(kernel.copy_state(0, 3, 2, error));
}

TEST(CgenLlvm, NativeMemoryCommitsAtThePhaseBarrierWithoutCppWrappers) {
  Cgen_llvm::Memory memory;
  memory.data    = 0;
  memory.pending = 1;
  memory.bits    = 13;
  memory.size    = 8;
  memory.writes  = 1;
  Cgen_llvm evaluate("native_memory_evaluate",
                     Cgen_llvm::State_layout{
                         3,
                         {{0, 1, true}, {1, 16, true}, {2, 13, true}}
  });
  evaluate.bind_memory("mem", memory);
  ASSERT_TRUE(evaluate.memory_stage_write("mem", evaluate.input(0), evaluate.input(1), evaluate.input(2)));
  Cgen_llvm commit("native_memory_commit", Cgen_llvm::State_layout{3, {}});
  commit.bind_memory("mem", memory);
  ASSERT_TRUE(commit.memory_commit("mem"));
  std::string error;
  const auto  eval_path   = std::filesystem::temp_directory_path() / "livehd-native-memory-evaluate.o";
  const auto  commit_path = std::filesystem::temp_directory_path() / "livehd-native-memory-commit.o";
  ASSERT_TRUE(evaluate.write_object(eval_path.string(), error)) << error;
  ASSERT_TRUE(commit.write_object(commit_path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(eval_path.string(), error)) << error;
  ASSERT_TRUE(objects.load(commit_path.string(), error)) << error;
  auto eval_fn = objects.lookup("native_memory_evaluate", error);
  ASSERT_NE(eval_fn, nullptr) << error;
  auto commit_fn = objects.lookup("native_memory_commit", error);
  ASSERT_NE(commit_fn, nullptr) << error;
  uint64_t data[8]     = {};
  uint64_t pending[5]  = {};
  void*    resources[] = {data, pending};
  uint64_t state[]     = {1, 3, 55};
  eval_fn(state, resources);
  EXPECT_EQ(data[3], 0u);  // capture must not publish before the commit barrier
  commit_fn(state, resources);
  EXPECT_EQ(data[3], 55u);
  EXPECT_EQ(pending[4], 0u);
  state[0] = 0;
  state[2] = 99;
  eval_fn(state, resources);
  commit_fn(state, resources);
  EXPECT_EQ(data[3], 55u);
  // An out-of-array address never creates a pending write.
  state[0] = 1;
  state[1] = 8;
  eval_fn(state, resources);
  EXPECT_EQ(pending[4], 0u);
  commit_fn(state, resources);
  std::filesystem::remove(eval_path);
  std::filesystem::remove(commit_path);
}

TEST(CgenLlvm, OrderedMemoryWritesNeedNoPendingStorage) {
  Cgen_llvm::Memory memory;
  memory.data         = 0;
  memory.direct_write = true;
  memory.bits         = 16;
  memory.size         = 4;
  memory.lanes        = 2;
  Cgen_llvm kernel("ordered_memory",
                   Cgen_llvm::State_layout{
                       5,
                       {{0, 2, true}, {1, 8, true}, {2, 16, true}}
  });
  kernel.bind_memory("mem", memory);
  // Read, masked write, read is one ordered color. No pending resource exists.
  auto old = kernel.memory_read("mem", kernel.input(1), 16, true);
  ASSERT_TRUE(kernel.memory_stage_write("mem", kernel.input(0), kernel.input(1), kernel.input(2)));
  auto next = kernel.memory_read("mem", kernel.input(1), 16, true);
  // Reusing data after a conditional write must not reuse a load defined only
  // on its taken branch.
  ASSERT_TRUE(kernel.memory_stage_write("mem", kernel.input(0), kernel.input(1), kernel.input(2)));
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(3, 3, old, {}, error)) << error;
  ASSERT_TRUE(kernel.add_state_output(4, 4, next, {}, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-ordered-memory.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  const auto fn = objects.lookup("ordered_memory", error);
  ASSERT_NE(fn, nullptr) << error;
  uint64_t data[]      = {0, 0xabcd, 0, 0};
  void*    resources[] = {data};
  uint64_t state[]     = {1, 1, 0x1234, 0, 0};
  fn(state, resources);
  EXPECT_EQ(state[3], 0xabcdu);
  EXPECT_EQ(state[4], 0xab34u);
  EXPECT_EQ(data[1], 0xab34u);
  fn(state, resources);
  EXPECT_EQ(data[1], 0xab34u);
  state[0] = 2;
  fn(state, resources);
  EXPECT_EQ(data[1], 0x1234u);
  state[0] = 0;
  state[2] = 0xffff;
  fn(state, resources);
  EXPECT_EQ(data[1], 0x1234u);
  state[0] = 3;
  state[1] = 4;
  fn(state, resources);
  EXPECT_EQ(state[3], 0u);
  EXPECT_EQ(state[4], 0u);
  std::filesystem::remove(path);
}

// Exercise a single shifted base, several register arguments, and the
// descriptor-backed ABI with enough independently moving regions to spill.
TEST(CgenLlvm, SharedKernelUsesEachInstancesStateAndCacheBindings) {
  const auto path     = std::filesystem::temp_directory_path() / "livehd-shared-kernel.o";
  const auto cache    = path.string() + ".k";
  size_t     revision = 0;
  for (size_t stride : {1, 2, 3, 3}) {
    ++revision;
    const size_t                           slots = stride == 2 ? 3 : 10;
    std::vector<Cgen_llvm::Kernel_binding> instances(2);
    std::string                            shape, error;
    for (size_t n = 0; n < instances.size(); ++n) {
      std::vector<Cgen_llvm::State_input> inputs;
      for (size_t i = 0; i < slots; ++i) {
        inputs.push_back({n == 0 ? i : 32 + stride * i, 64, true});
      }
      Cgen_llvm kernel("instance" + std::to_string(n), Cgen_llvm::State_layout{128, inputs});
      for (size_t i = 0; i < slots; ++i) {
        const size_t out = inputs[i].word + 64;
        ASSERT_TRUE(kernel.add_state_output(out,
                                            out,
                                            kernel.input(i),
                                            {
                                                {127, uint64_t{1} << (revision + n)}
        },
                                            error))
            << error;
      }
      std::string code;
      ASSERT_TRUE(kernel.encode_kernel(code, instances[n], error)) << error;
      if (n == 0) {
        shape = std::move(code);
      } else {
        ASSERT_EQ(code, shape);
      }
    }
    size_t count = 0;
    for (int build = 0; build < 2; ++build) {
      ASSERT_TRUE(Cgen_llvm::write_kernel_group(shape, instances, path.string(), cache, false, count, error)) << error;
      EXPECT_GT(count, 0u);
    }
    livehd::sim::Native_objects objects;
    ASSERT_TRUE(objects.load(path.string(), error)) << error;
    std::vector<uint64_t> state(128), expected(128);
    for (size_t i = 0; i < 64; ++i) {
      state[i] = expected[i] = 17 + i;
    }
    for (size_t n = 0; n < instances.size(); ++n) {
      const auto fn = objects.lookup(instances[n].name, error);
      ASSERT_NE(fn, nullptr) << error;
      fn(state.data(), nullptr);
      for (size_t i = 0; i < slots; ++i) {
        const size_t offset   = n == 0 ? i : 32 + stride * i;
        expected[offset + 64] = expected[offset];
      }
      expected[127] |= uint64_t{1} << (revision + n);
      EXPECT_EQ(state, expected);
      // An unchanged value must leave the dirty scheduler word clear.
      state[127] = expected[127] = 0;
      fn(state.data(), nullptr);
      EXPECT_EQ(state, expected);
    }
  }
  std::filesystem::remove(path);
  std::filesystem::remove(cache);
}

TEST(CgenLlvm, SharedKernelBindsPackedSpillsAtDifferentBytes) {
  if constexpr (std::endian::native != std::endian::little) {
    GTEST_SKIP() << "Private simulator spills are byte-packed on little-endian hosts";
  }
  const auto                             path = std::filesystem::temp_directory_path() / "livehd-shared-byte-lanes.o";
  const std::array<uint32_t, 2>          input_bits{56, 16};
  const std::array<int, 2>               output_bytes{2, 7};
  std::vector<Cgen_llvm::Kernel_binding> instances(2);
  std::string                            shape, error;
  for (unsigned n = 0; n < 2; ++n) {
    Cgen_llvm kernel("copy_lane" + std::to_string(n), Cgen_llvm::State_layout{4, {{n, 7, false, input_bits[n]}}});
    const std::vector<Cgen_llvm::Dirty_mask> dirty{
        {3, uint64_t{1} << n}
    };
    ASSERT_TRUE(kernel.add_state_output(2, 2, kernel.input(0), dirty, error, output_bytes[n])) << error;
    std::string code;
    ASSERT_TRUE(kernel.encode_kernel(code, instances[n], error)) << error;
    if (n == 0) {
      shape = code;
    } else {
      ASSERT_EQ(code, shape);
    }
  }
  size_t count = 0;
  ASSERT_TRUE(Cgen_llvm::write_kernel_group(shape, instances, path.string(), {}, false, count, error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  std::array<uint64_t, 4> state{0xca00000000000000ull, 0xf70000, ~0ull, 0};
  auto                    expected = state;
  for (unsigned n = 0; n < 2; ++n) {
    const auto fn = objects.lookup(instances[n].name, error);
    ASSERT_NE(fn, nullptr) << error;
    fn(state.data(), nullptr);
    const unsigned dst = output_bytes[n] * 8;
    expected[2]        = (expected[2] & ~(uint64_t{255} << dst)) | (((expected[n] >> input_bits[n]) & 127) << dst);
    expected[3]        = 1ull << n;
    EXPECT_EQ(state, expected);
    state[3] = expected[3] = 0;
    fn(state.data(), nullptr);
    EXPECT_EQ(state, expected);
  }
  std::filesystem::remove(path);
}

TEST(CgenLlvm, ReadingTwoPackedLanesBeforeOverwritingTheirWord) {
  const auto  path = std::filesystem::temp_directory_path() / "livehd-coalesced-lanes.o";
  Cgen_llvm   kernel("read_two_lanes",
                     Cgen_llvm::State_layout{
                         2,
                         {{0, 7, true, 1}, {0, 17, true, 40}},
                         true
  });
  std::string error;
  ASSERT_TRUE(kernel.add_state_output(0, 0, kernel.input(0), {}, error)) << error;
  ASSERT_TRUE(kernel.add_state_output(1, 1, kernel.input(1), {}, error)) << error;
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  auto fn = objects.lookup("read_two_lanes", error);
  ASSERT_NE(fn, nullptr) << error;
  const uint64_t          input = 0x01ac3400000000feull;
  std::array<uint64_t, 2> state{input, 0};
  fn(state.data(), nullptr);
  EXPECT_EQ(state[0], (input >> 1) & 127);
  EXPECT_EQ(state[1], (input >> 40) & 0x1ffff);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, CommitCopiesOnlyPendingWordsInInstanceFrames) {
  Cgen_llvm                          kernel("scatter_commit", Cgen_llvm::State_layout{128, {}});
  std::vector<Cgen_llvm::State_span> spans;
  std::vector<uint64_t>              state(128);
  for (size_t i = 0; i < state.size(); ++i) {
    state[i] = 1 + i;
  }
  auto   expected = state;
  size_t source   = 64;
  for (size_t i = 0; i < 12; ++i) {
    spans.push_back({i * 4, i % 3 + 1});
    for (size_t j = 0; j < spans.back().words; ++j) {
      expected[i * 4 + j] = state[source++];
    }
  }
  std::string error;
  ASSERT_TRUE(kernel.commit_state(64, spans, error)) << error;
  auto path = std::filesystem::temp_directory_path() / "livehd-scatter-commit.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  auto fn = objects.lookup("scatter_commit", error);
  ASSERT_NE(fn, nullptr) << error;
  fn(state.data(), nullptr);
  EXPECT_EQ(state, expected);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, OrderedMemoryAccessesArePlainLoadsAndStores) {
  for (const bool write : {false, true}) {
    Cgen_llvm::Memory memory;
    memory.data         = 0;
    memory.direct_write = true;
    memory.bits         = 64;
    memory.size         = 4;
    Cgen_llvm kernel("plain_memory", Cgen_llvm::State_layout{2, {{0, 2, true}}});
    kernel.bind_memory("mem", memory);
    std::string error;
    if (write) {
      ASSERT_TRUE(kernel.memory_stage_write("mem", kernel.constant(1, 1), kernel.input(0), kernel.constant(64, 42)));
    } else {
      auto value = kernel.memory_read("mem", kernel.input(0), 64, true);
      ASSERT_TRUE(kernel.add_state_output(1, 1, value, {}, error)) << error;
    }
    const auto path = std::filesystem::temp_directory_path() / "livehd-plain-memory.bc";
    ASSERT_TRUE(kernel.write_bitcode(path.string(), error, false)) << error;
    auto buffer = llvm::MemoryBuffer::getFile(path.string());
    ASSERT_TRUE(buffer);
    llvm::LLVMContext context;
    auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
    ASSERT_TRUE(module);
    size_t loads = 0, stores = 0;
    for (const auto& function : **module) {
      for (const auto& block : function) {
        for (const auto& instruction : block) {
          EXPECT_FALSE(llvm::isa<llvm::CallBase>(instruction));
          EXPECT_FALSE(llvm::isa<llvm::SelectInst>(instruction));
          EXPECT_FALSE(llvm::isa<llvm::CondBrInst>(instruction));
          loads  += llvm::isa<llvm::LoadInst>(instruction);
          stores += llvm::isa<llvm::StoreInst>(instruction);
        }
      }
    }
    // Address and array pointer loads are ABI plumbing. A write must not load
    // the old element or a change flag; a read adds exactly one element load.
    EXPECT_EQ(loads, write ? 2u : 3u);
    EXPECT_EQ(stores, 1u);
    std::filesystem::remove(path);
  }
}

TEST(CgenLlvm, ObjectOwnedStateIsPrivateAndIndependentAcrossInstances) {
  livehd::sim::Compile_workers          workers(2);
  std::vector<std::future<std::string>> jobs;
  std::vector<std::filesystem::path>    paths;
  for (unsigned i = 0; i < 2; ++i) {
    paths.push_back(std::filesystem::temp_directory_path() / ("livehd-native-private-" + std::to_string(i) + ".o"));
    jobs.push_back(workers.submit([i, path = paths.back()] {
      // Deliberately identical local names in different objects. The public
      // port is word 0; the counter at word 1 is private to this color instance.
      Cgen_llvm   kernel("private_counter", Cgen_llvm::State_layout{2, {{1, 64, true}}});
      const auto  next = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.constant(64, 1), 64, true);
      std::string error;
      if (!kernel.add_state_output(0,
                                   0,
                                   next,
                                   {
      },
                                   error)
          || !kernel.add_state_output(1, 1, next, {}, error)
          || !kernel.write_state_object(path.string(), "counter_image_" + std::to_string(i), 1, {{1, 40 + i}}, error)) {
        return error;
      }
      return std::string{};
    }));
  }
  std::unique_ptr<livehd::sim::Native_instance> survivor;
  {
    livehd::sim::Native_objects objects;
    for (unsigned i = 0; i < paths.size(); ++i) {
      ASSERT_TRUE(jobs[i].get().empty());
      std::string error;
      auto        object = llvm::object::ObjectFile::createObjectFile(paths[i].string());
      ASSERT_TRUE(object) << llvm::toString(object.takeError());
      size_t exports = 0;
      for (const auto& symbol : object->getBinary()->symbols()) {
        auto flags = symbol.getFlags();
        ASSERT_TRUE(flags) << llvm::toString(flags.takeError());
        if ((*flags & llvm::object::BasicSymbolRef::SF_Global) != 0) {
          auto name = symbol.getName();
          ASSERT_TRUE(name) << llvm::toString(name.takeError());
          const std::string prefix = object->getBinary()->isMachO() ? "_" : "";
          EXPECT_EQ(name->str(), prefix + "counter_image_" + std::to_string(i));
          EXPECT_EQ(*flags & llvm::object::BasicSymbolRef::SF_Undefined, 0u);
          ++exports;
        }
      }
      EXPECT_EQ(exports, 1u);
      ASSERT_TRUE(objects.load(paths[i].string(), error)) << error;
      auto first  = objects.instantiate("counter_image_" + std::to_string(i), error);
      auto second = objects.instantiate("counter_image_" + std::to_string(i), error);
      ASSERT_NE(first, nullptr) << error;
      ASSERT_NE(second, nullptr) << error;
      ASSERT_EQ(first->state().size(), 1u);
      ASSERT_EQ(second->state().size(), 1u);
      EXPECT_EQ(first->state()[0], 0u);
      for (unsigned cycle = 0; cycle < 100; ++cycle) {
        first->step();
        EXPECT_EQ(first->state()[0], 41 + i + cycle);
      }
      EXPECT_EQ(second->state()[0], 0u);
      second->step();
      EXPECT_EQ(second->state()[0], 41 + i);
      first->reset();
      EXPECT_EQ(first->state()[0], 0u);
      first->step();
      EXPECT_EQ(first->state()[0], 41 + i);
      survivor = std::move(second);
      std::filesystem::remove(paths[i]);
    }
  }
  // Code and constants must outlive their loader while an instance uses them.
  survivor->step();
  EXPECT_EQ(survivor->state()[0], 43u);
}

TEST(CgenLlvm, NativeStateDescriptorRejectsInvalidInitialization) {
  const auto  path = std::filesystem::temp_directory_path() / "livehd-native-bad-state.o";
  Cgen_llvm   kernel("private_counter", Cgen_llvm::State_layout{2, {}});
  std::string error;
  EXPECT_FALSE(kernel.write_state_object(path.string(), "", 1, {}, error));
  EXPECT_FALSE(kernel.write_state_object(path.string(), "private_counter", 1, {}, error));
  EXPECT_FALSE(kernel.write_state_object(path.string(), "image", 3, {}, error));
  EXPECT_FALSE(kernel.write_state_object(path.string(),
                                         "image",
                                         1,
                                         {
                                             {2, 42}
  },
                                         error));
  EXPECT_FALSE(kernel.write_state_object(path.string(),
                                         "image",
                                         1,
                                         {
                                             {1, 42},
                                             {1, 43}
  },
                                         error));
  // Zero-only defaults need no table. An object with no public words is valid.
  ASSERT_TRUE(kernel.write_state_object(path.string(),
                                        "image",
                                        0,
                                        {
                                            {1, 0}
  },
                                        error))
      << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  auto instance = objects.instantiate("image", error);
  ASSERT_NE(instance, nullptr) << error;
  EXPECT_TRUE(instance->state().empty());
  instance->step();
  std::filesystem::remove(path);
}

TEST(CgenLlvm, ScalarResultsPackMultipleWidthsIntoOneRegister) {
  Cgen_llvm   kernel("packed_results",
                     {
                         { 8, false},
                         {56,  true}
  },
                     true);
  std::string error;
  auto        negative = kernel.binary(Cgen_llvm::Binary_op::lt, kernel.input(0), kernel.constant(8, 0, false), 1, true);
  ASSERT_TRUE(kernel.add_output(0, negative, error)) << error;
  ASSERT_TRUE(kernel.add_output(1, kernel.resize(kernel.input(0), 7, false), error)) << error;
  ASSERT_TRUE(kernel.add_output(2, kernel.input(1), error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-packed-results.o";
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  using Kernel_function = uint64_t (*)(uint64_t, uint64_t, void*);
  const auto run        = std::bit_cast<Kernel_function>(objects.lookup("packed_results", error));
  ASSERT_NE(run, nullptr) << error;
  for (uint64_t a : {0, 1, 63, 127, 128, 255}) {
    for (uint64_t b : {uint64_t{0}, uint64_t{0x00abcdef87654321}, uint64_t{0xffffffffffffffff}}) {
      EXPECT_EQ(run(a, b, nullptr), ((a >> 7) & 1) | ((a & 127) << 1) | ((b & 0x00ffffffffffffffULL) << 8));
    }
  }
  std::filesystem::remove(path);
}

TEST(CgenLlvm, ScalarResultsRejectMoreThanOneRegister) {
  Cgen_llvm   kernel("too_wide",
                     {
                         {64, true}
  },
                     true);
  std::string error;
  ASSERT_TRUE(kernel.add_output(0, kernel.input(0), error)) << error;
  ASSERT_TRUE(kernel.add_output(1, kernel.constant(1, 1), error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-too-wide-scalar.o";
  EXPECT_FALSE(kernel.write_object(path.string(), error));
  EXPECT_NE(error.find("exceed 64 packed bits"), std::string::npos);
  std::filesystem::remove(path);
}

TEST(CgenLlvm, NativeScalarLoopUnpacksAllResults) {
  Cgen_llvm   kernel("packed_loop_body",
                     {
                         {8, true},
                         {8, true}
  },
                     true);
  std::string error;
  auto        sum = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.input(1), 8, true);
  ASSERT_TRUE(kernel.add_output(0, sum, error)) << error;
  ASSERT_TRUE(kernel.add_output(1, kernel.input(0), error)) << error;
  ASSERT_TRUE(kernel.add_output(2, kernel.resize(kernel.input(0), 1, true), error)) << error;
  Cgen_llvm::Loop_layout layout;
  layout.inputs = {
      {8, true},
      {8, true}
  };
  layout.bindings = {
      {0, 0},
      {1, 0}
  };
  layout.index   = 0;
  layout.carries = {
      {1, 0}
  };
  ASSERT_TRUE(kernel.add_loop("packed_loop", layout, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-packed-loop.bc";
  ASSERT_TRUE(kernel.write_bitcode(path.string(), error)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  ASSERT_FALSE(llvm::verifyModule(**module, &llvm::errs()));
  const auto* fn = (*module)->getFunction("packed_loop");
  ASSERT_NE(fn, nullptr);
  bool rolled = false;
  for (const auto& block : *fn) {
    for (const auto& instruction : block) {
      EXPECT_FALSE(llvm::isa<llvm::CallBase>(instruction));
      rolled |= instruction.getMetadata(llvm::LLVMContext::MD_loop) != nullptr;
    }
  }
  EXPECT_TRUE(rolled);
  const auto object = path.string() + ".o";
  ASSERT_TRUE(kernel.write_object(object, error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object, error)) << error;
  using Loop      = void (*)(const uint64_t*, uint64_t*, uint64_t, int64_t, int64_t);
  const auto loop = std::bit_cast<Loop>(objects.lookup("packed_loop", error));
  ASSERT_NE(loop, nullptr) << error;
  uint64_t inputs[] = {99, 200};
  for (uint64_t count : {0, 1, 8, 300}) {
    for (int64_t step : {-1, 1}) {
      uint64_t output[] = {12345, 12345, 12345};
      loop(inputs, output, count, 252, step);
      uint64_t expected = 200, last = 0;
      for (uint64_t i = 0; i < count; ++i) {
        last     = (252 + i * static_cast<uint64_t>(step)) & 255;
        expected = (expected + last) & 255;
      }
      EXPECT_EQ(output[0], expected);
      EXPECT_EQ(output[1], last);
      EXPECT_EQ(output[2], last & 1);
    }
  }
  std::filesystem::remove(path);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, MultipleColorBodiesInlineIntoOneRolledLoop) {
  // Two independently emitted colors, one scalar and one packed, chained
  // through a temporary. This used to require a scheduler visit per trip.
  std::string                                  error;
  const std::vector<std::pair<uint32_t, bool>> ports{
      {64, true},
      {64, true}
  };
  Cgen_llvm first("first", ports, true);
  ASSERT_TRUE(first.add_output(0, first.binary(Cgen_llvm::Binary_op::add, first.input(0), first.input(1), 64, true), error));
  Cgen_llvm::Inline_body scalar{first.sharing_key(error), ports, {{64, true}}, true};
  Cgen_llvm              second("second", ports);
  const auto             sum = second.binary(Cgen_llvm::Binary_op::add, second.input(0), second.input(1), 64, true);
  ASSERT_TRUE(second.add_output(0, second.mux(second.input(1), second.input(0), sum, 64, true), error));
  Cgen_llvm::Inline_body        packed{second.sharing_key(error), ports, {{64, true}}, false};
  Cgen_llvm                     body("composed", ports);
  std::vector<Cgen_llvm::Value> a, b;
  ASSERT_TRUE(body.inline_body(scalar, {body.input(0), body.input(1)}, a, error)) << error;
  ASSERT_TRUE(body.inline_body(packed, {a[0], body.input(0)}, b, error)) << error;
  // Repeated import must not resolve to or retain another occurrence's body.
  ASSERT_TRUE(body.inline_body(scalar, {b[0], body.constant(64, 1)}, a, error)) << error;
  ASSERT_TRUE(body.add_output(0, a[0], error)) << error;
  Cgen_llvm::Loop_layout layout;
  layout.inputs   = ports;
  layout.bindings = {
      {0, 0},
      {1, 0}
  };
  layout.index   = 0;
  layout.carries = {
      {1, 0}
  };
  ASSERT_TRUE(body.add_loop("composed_loop", layout, error, false)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-composed-loop.bc";
  ASSERT_TRUE(body.write_bitcode(path.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  auto* fn = (*module)->getFunction("composed_loop");
  ASSERT_NE(fn, nullptr);
  unsigned rolled = 0;
  for (const auto& block : *fn) {
    for (const auto& instruction : block) {
      if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        // LLVM 23 can vectorize the composed reduction. Its reduction
        // intrinsic lowers to instructions; color bodies must stay inlined.
        ASSERT_NE(call->getCalledFunction(), nullptr);
        EXPECT_EQ(call->getCalledFunction()->getIntrinsicID(), llvm::Intrinsic::vector_reduce_add);
      }
      EXPECT_FALSE(llvm::isa<llvm::AllocaInst>(instruction));
      if (const auto* md = instruction.getMetadata(llvm::LLVMContext::MD_loop)) {
        for (unsigned i = 1; i < md->getNumOperands(); ++i) {
          const auto* property = llvm::dyn_cast<llvm::MDNode>(md->getOperand(i));
          if (property && property->getNumOperands() == 1) {
            const auto* name  = llvm::dyn_cast<llvm::MDString>(property->getOperand(0));
            rolled           += name && name->getString() == "llvm.loop.unroll.disable";
          }
        }
      }
    }
  }
  // One rolled loop, optionally paired with a scalar vectorization remainder.
  EXPECT_GE(rolled, 1u);
  EXPECT_LE(rolled, 2u);
  const auto object = path.string() + ".o";
  ASSERT_TRUE(body.write_object(object, error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object, error)) << error;
  using Loop      = void (*)(const uint64_t*, uint64_t*, uint64_t, int64_t, int64_t);
  const auto loop = std::bit_cast<Loop>(objects.lookup("composed_loop", error));
  ASSERT_NE(loop, nullptr) << error;
  for (uint64_t count : {0, 1, 4, 257, 5000}) {
    uint64_t inputs[] = {99, 7}, outputs[] = {0};
    loop(inputs, outputs, count, 0, 1);
    EXPECT_EQ(outputs[0], 7 + count * count);
  }
  std::filesystem::remove(path);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, NativeReductionStaysRolledWithNoBodyCall) {
  for (unsigned variant = 0; variant < 4; ++variant) {
    const bool  scalar  = (variant & 1) != 0;
    const bool  bounded = (variant & 2) != 0;
    Cgen_llvm   kernel("body",
                       {
                           { 8, false},
                           {64,  true}
    },
                       scalar);
    std::string error;
    const auto  sum = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.input(1), 64, true);
    ASSERT_TRUE(kernel.add_output(0, sum, error)) << error;
    Cgen_llvm::Loop_layout layout;
    layout.inputs = {
        {64,  true}, // declared input unused by the body
        { 8, false},
        {64,  true}
    };
    layout.bindings = {
        {1, 0},
        {2, 0}
    };
    layout.index   = 1;
    layout.carries = {
        {2, 0}
    };
    layout.index_bits = bounded ? 4 : 0;
    ASSERT_TRUE(kernel.add_loop("reduction", layout, error)) << error;
    const auto path = std::filesystem::temp_directory_path() / "livehd-native-reduction.bc";
    ASSERT_TRUE(kernel.write_bitcode(path.string(), error)) << error;
    auto buffer = llvm::MemoryBuffer::getFile(path.string());
    ASSERT_TRUE(buffer);
    llvm::LLVMContext context;
    auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
    ASSERT_TRUE(module);
    const auto* fn = (*module)->getFunction("reduction");
    ASSERT_NE(fn, nullptr);
    unsigned rolled = 0;
    for (const auto& block : *fn) {
      for (const auto& inst : block) {
        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          // Vector reductions lower to instructions, never an external body
          // call. O2 may pair a vector loop with a scalar remainder.
          ASSERT_NE(call->getCalledFunction(), nullptr);
          EXPECT_TRUE(call->getCalledFunction()->isIntrinsic());
        }
        EXPECT_FALSE(llvm::isa<llvm::AllocaInst>(inst));
        if (const auto* md = inst.getMetadata(llvm::LLVMContext::MD_loop)) {
          for (unsigned i = 1; i < md->getNumOperands(); ++i) {
            const auto* property = llvm::dyn_cast<llvm::MDNode>(md->getOperand(i));
            if (!property || property->getNumOperands() != 1) {
              continue;
            }
            const auto* name = llvm::dyn_cast<llvm::MDString>(property->getOperand(0));
            if (name && name->getString() == "llvm.loop.unroll.disable") {
              ++rolled;
            }
          }
        }
      }
    }
    EXPECT_GE(rolled, 1u);
    EXPECT_LE(rolled, 2u);
    const auto object = path.string() + ".o";
    ASSERT_TRUE(kernel.write_object(object, error)) << error;
    livehd::sim::Native_objects objects;
    ASSERT_TRUE(objects.load(object, error)) << error;
    using Loop      = void (*)(const uint64_t*, uint64_t*, uint64_t, int64_t, int64_t);
    const auto loop = std::bit_cast<Loop>(objects.lookup("reduction", error));
    ASSERT_NE(loop, nullptr) << error;
    const uint64_t inputs[]  = {0x12345678, 99, 100};
    uint64_t       outputs[] = {0};
    loop(inputs, outputs, 0, 5, -1);
    EXPECT_EQ(outputs[0], 100u);
    loop(inputs, outputs, 4, 1, 1);
    EXPECT_EQ(outputs[0], 110u);
    loop(inputs, outputs, 16, 15, -1);
    EXPECT_EQ(outputs[0], 220u);
    if (!bounded) {
      loop(inputs, outputs, 5, 2, -1);
      EXPECT_EQ(outputs[0], 100u);
      loop(inputs, outputs, 100000, 0, 1);
      int64_t expected = 100;
      for (uint64_t i = 0; i < 100000; ++i) {
        expected += static_cast<int8_t>(i);
      }
      EXPECT_EQ(outputs[0], static_cast<uint64_t>(expected));
    }
    std::filesystem::remove(path);
    std::filesystem::remove(object);
  }
}

TEST(CgenLlvm, AbsorbingBooleanCarrySkipsReadsButRetainsOtherOutputs) {
  for (bool conjunction : {false, true}) {
    Cgen_llvm   kernel("carry_body",
                       {
                           { 64, false},
                           {256,  true},
                           {  1,  true}
    });
    std::string error;
    auto        index      = kernel.input(0);
    auto        next_index = kernel.binary(Cgen_llvm::Binary_op::add, index, kernel.constant(64, 17), 64, true);
    auto        a          = kernel.dynamic_extract(kernel.input(1), index, 1, 1, true);
    auto        b          = kernel.dynamic_extract(kernel.input(1), next_index, 1, 1, true);
    auto        expensive  = kernel.binary(Cgen_llvm::Binary_op::bit_xor, a, b, 1, true);
    auto        value      = kernel.binary(conjunction ? Cgen_llvm::Binary_op::bit_and : Cgen_llvm::Binary_op::bit_or,
                                           kernel.input(2),
                                           expensive,
                                           1,
                                           true);
    ASSERT_TRUE(kernel.add_output(0, value, error)) << error;
    ASSERT_TRUE(kernel.add_output(1, index, error)) << error;
    Cgen_llvm::Loop_layout layout;
    layout.inputs = {
        { 64, false},
        {256,  true},
        {  1,  true}
    };
    layout.bindings = {
        {0, 0},
        {1, 0},
        {2, 0}
    };
    layout.index   = 0;
    layout.carries = {
        {2, 0}
    };
    ASSERT_TRUE(kernel.add_loop("carry_loop", layout, error)) << error;
    const auto path = std::filesystem::temp_directory_path() / (conjunction ? "livehd-and-carry.bc" : "livehd-or-carry.bc");
    ASSERT_TRUE(kernel.write_bitcode(path.string(), error)) << error;
    auto buffer = llvm::MemoryBuffer::getFile(path.string());
    ASSERT_TRUE(buffer);
    llvm::LLVMContext context;
    auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
    ASSERT_TRUE(module);
    ASSERT_FALSE(llvm::verifyModule(**module, &llvm::errs()));
    const auto* fn = (*module)->getFunction("carry_loop");
    ASSERT_NE(fn, nullptr);
    bool guarded_read = false;
    for (const auto& block : *fn) {
      if (block.getName().starts_with("carry.eval")) {
        for (const auto& instruction : block) {
          guarded_read |= llvm::isa<llvm::LoadInst>(instruction);
        }
      }
    }
    EXPECT_TRUE(guarded_read);
    const auto object = path.string() + ".o";
    ASSERT_TRUE(kernel.write_object(object, error)) << error;
    livehd::sim::Native_objects objects;
    ASSERT_TRUE(objects.load(object, error)) << error;
    using Loop      = void (*)(const uint64_t*, uint64_t*, uint64_t, int64_t, int64_t);
    const auto loop = std::bit_cast<Loop>(objects.lookup("carry_loop", error));
    ASSERT_NE(loop, nullptr) << error;
    uint64_t inputs[] = {0, 0x123456789abcdef0ULL, 0xfedcba9876543210ULL, 0xaaaaaaaa55555555ULL, 0xf0f00f0f96966969ULL, 0};
    for (uint64_t initial : {0, 1}) {
      inputs[5] = initial;
      for (int64_t first : {-20, 0, 63, 255, 300}) {
        for (int64_t step : {-1, 1}) {
          for (uint64_t count : {0, 1, 40, 320}) {
            uint64_t outputs[] = {42, 42};
            loop(inputs, outputs, count, first, step);
            bool       expected = initial != 0;
            uint64_t   last     = 0;
            const auto bit
                = [&](uint64_t position) { return position < 256 && ((inputs[1 + position / 64] >> (position % 64)) & 1) != 0; };
            for (uint64_t i = 0; i < count; ++i) {
              last               = static_cast<uint64_t>(first) + i * static_cast<uint64_t>(step);
              const bool operand = bit(last) != bit(last + 17);
              expected           = conjunction ? expected && operand : expected || operand;
            }
            EXPECT_EQ(outputs[0], static_cast<uint64_t>(expected));
            EXPECT_EQ(outputs[1], last);
          }
        }
      }
    }
    std::filesystem::remove(path);
    std::filesystem::remove(object);
  }
}

TEST(CgenLlvm, NativeLoopRetainsWideCarriesWhenInactive) {
  Cgen_llvm   kernel("active_body",
                     {
                         {  8, true},
                         {128, true},
                         {  1, true},
                         {  8, true}
  });
  std::string error;
  auto        sum    = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(1), kernel.input(0), 128, true);
  auto        active = kernel.binary(Cgen_llvm::Binary_op::lt, kernel.input(0), kernel.constant(8, 2), 1, true);
  auto        narrow = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(3), kernel.constant(8, 3), 8, true);
  ASSERT_TRUE(kernel.add_output(0, sum, error));
  ASSERT_TRUE(kernel.add_output(1, active, error));
  ASSERT_TRUE(kernel.add_output(2, narrow, error));
  Cgen_llvm::Loop_layout layout;
  layout.inputs = {
      {  8, true},
      {128, true},
      {  1, true},
      {  8, true}
  };
  layout.bindings = {
      {0, 0},
      {1, 0},
      {2, 0},
      {3, 0}
  };
  layout.index       = 0;
  layout.activation  = 2;
  layout.next_active = 1;
  layout.carries     = {
      {1, 0},
      {3, 2}
  };
  ASSERT_TRUE(kernel.add_loop("active_loop", layout, error)) << error;
  const auto path    = std::filesystem::temp_directory_path() / "livehd-active-loop.o";
  const auto bitcode = path.string() + ".bc";
  ASSERT_TRUE(kernel.write_bitcode(bitcode, error)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(bitcode);
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  const auto* fn = (*module)->getFunction("active_loop");
  ASSERT_NE(fn, nullptr);
  for (const auto& block : *fn) {
    for (const auto& instruction : block) {
      EXPECT_FALSE(llvm::isa<llvm::AllocaInst>(instruction));
      EXPECT_FALSE(llvm::isa<llvm::CallBase>(instruction));
    }
  }
  ASSERT_TRUE(kernel.write_object(path.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  using Loop      = void (*)(const uint64_t*, uint64_t*, uint64_t, int64_t, int64_t);
  const auto loop = std::bit_cast<Loop>(objects.lookup("active_loop", error));
  ASSERT_NE(loop, nullptr) << error;
  uint64_t inputs[]   = {0, UINT64_MAX, 7, 1, 250};
  uint64_t outputs[4] = {};
  loop(inputs, outputs, 0, 0, 1);
  EXPECT_EQ(outputs[0], UINT64_MAX);
  EXPECT_EQ(outputs[1], 7u);
  EXPECT_EQ(outputs[2], 0u);
  EXPECT_EQ(outputs[3], 250u);
  loop(inputs, outputs, 10, 0, 1);
  EXPECT_EQ(outputs[0], 2u);
  EXPECT_EQ(outputs[1], 8u);
  EXPECT_EQ(outputs[2], 0u);
  EXPECT_EQ(outputs[3], 3u);
  inputs[3] = 0;
  loop(inputs, outputs, 10, 0, 1);
  EXPECT_EQ(outputs[0], UINT64_MAX);
  EXPECT_EQ(outputs[1], 7u);
  EXPECT_EQ(outputs[3], 250u);
  std::filesystem::remove(path);
  std::filesystem::remove(bitcode);
}

TEST(CgenLlvm, NativeLoopSharingIgnoresEntryAndInlineScopeNames) {
  const auto make = [](std::string_view name, size_t carry_input) {
    Cgen_llvm   kernel(name,
                       {
                           {8, true},
                           {8, true}
    });
    std::string error;
    const auto  sum = kernel.binary(Cgen_llvm::Binary_op::add, kernel.input(0), kernel.input(1), 8, true);
    EXPECT_TRUE(kernel.add_output(0, sum, error)) << error;
    Cgen_llvm::Loop_layout layout;
    layout.inputs = {
        {8, true},
        {8, true}
    };
    layout.bindings = {
        {0, 0},
        {1, 0}
    };
    layout.carries = {
        {carry_input, 0}
    };
    EXPECT_TRUE(kernel.add_loop(std::string(name) + "_loop", layout, error)) << error;
    return kernel.sharing_key(error);
  };
  const auto first = make("phase_one", 0);
  ASSERT_FALSE(first.empty());
  EXPECT_EQ(first, make("phase_two", 0));
  EXPECT_NE(first, make("phase_one", 1));
}

namespace {
// One trip of a per-bit loop: acc | (x#[i] << (15 - i)), a 16-bit bit reversal
// over i in 0..<16. Rolled, every trip pays variable shifts.
Cgen_llvm::Inline_body bit_reverse_trip(std::string& error) {
  const std::vector<std::pair<uint32_t, bool>> ports{
      { 8, true}, // index
      {16, true}, // x
      {16, true}, // acc (carry)
  };
  Cgen_llvm  body("reverse_trip", ports);
  const auto index = body.resize(body.input(0), 16, true);
  const auto bit   = body.binary(Cgen_llvm::Binary_op::bit_and,
                                 body.binary(Cgen_llvm::Binary_op::lshr, body.input(1), index, 16, true),
                                 body.constant(16, 1),
                                 16,
                                 true);
  const auto pos   = body.binary(Cgen_llvm::Binary_op::sub, body.constant(16, 15), index, 16, true);
  const auto out   = body.binary(Cgen_llvm::Binary_op::bit_or,
                                 body.input(2),
                                 body.binary(Cgen_llvm::Binary_op::shl, bit, pos, 16, true),
                                 16,
                                 true);
  EXPECT_TRUE(body.add_output(0, out, error)) << error;
  return {body.sharing_key(error), ports, {{16, true}}, false};
}

Cgen_llvm::Loop_layout carry_loop_layout() {
  Cgen_llvm::Loop_layout layout;
  layout.inputs = {
      { 8, true},
      {16, true},
      {16, true},
  };
  layout.bindings = {
      {0, 0},
      {1, 0},
      {2, 0},
  };
  layout.index   = 0;
  layout.carries = {
      {2, 0}
  };
  return layout;
}

uint16_t reverse16(uint16_t x) {
  uint16_t r = 0;
  for (unsigned i = 0; i < 16; ++i) {
    r |= ((x >> i) & 1) << (15 - i);
  }
  return r;
}

struct Loop_shape {
  unsigned full     = 0;  // loops still marked llvm.loop.unroll.full
  unsigned disabled = 0;  // loops kept rolled (llvm.loop.unroll.disable)
  unsigned phis     = 0;
};

// Optimize `kernel` (state ABI: word 0 = x, word 1 = result), report the loops
// left in its native code, and check it against `expected` for many x.
Loop_shape run_reverse_kernel(Cgen_llvm& kernel, std::string_view name, const std::function<uint16_t(uint16_t)>& expected) {
  Loop_shape  shape;
  std::string error;
  const auto  path = std::filesystem::temp_directory_path() / (std::string("livehd-unroll-") + std::string(name) + ".bc");
  EXPECT_TRUE(kernel.write_bitcode(path.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  EXPECT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  EXPECT_TRUE(static_cast<bool>(module));
  const auto* fn = (*module)->getFunction(name);
  EXPECT_NE(fn, nullptr);
  for (const auto& block : *fn) {
    for (const auto& instruction : block) {
      shape.phis     += llvm::isa<llvm::PHINode>(instruction);
      const auto* md  = instruction.getMetadata(llvm::LLVMContext::MD_loop);
      for (unsigned i = 1; md && i < md->getNumOperands(); ++i) {
        const auto* property = llvm::dyn_cast<llvm::MDNode>(md->getOperand(i));
        const auto* key
            = property && property->getNumOperands() == 1 ? llvm::dyn_cast<llvm::MDString>(property->getOperand(0)) : nullptr;
        shape.full     += key && key->getString() == "llvm.loop.unroll.full";
        shape.disabled += key && key->getString() == "llvm.loop.unroll.disable";
      }
    }
  }
  const auto object = path.string() + ".o";
  EXPECT_TRUE(kernel.write_object(object, error, false)) << error;
  livehd::sim::Native_objects objects;
  EXPECT_TRUE(objects.load(object, error)) << error;
  const auto run = objects.lookup(std::string(name), error);
  EXPECT_NE(run, nullptr) << error;
  for (uint32_t x = 0; run && x < 0x10000; x += 0x1235) {
    uint64_t state[2] = {x, 0xdead};
    run(state, nullptr);
    EXPECT_EQ(state[1], expected(static_cast<uint16_t>(x))) << name << " x=" << x;
  }
  std::filesystem::remove(path);
  std::filesystem::remove(object);
  return shape;
}
}  // namespace

TEST(CgenLlvm, EmbeddedLoopFullyUnrollsSmallConstantTripBodies) {
  // A small per-bit loop embedded in its caller (sim br_flow_arb_rr shape)
  // leaves no loop in the native kernel: every lane index is a constant.
  std::string error;
  const auto  trip = bit_reverse_trip(error);
  ASSERT_FALSE(trip.bitcode.empty()) << error;
  Cgen_llvm                     kernel("unrolled_reverse", Cgen_llvm::State_layout{2, {{0, 16, true}}});
  std::vector<Cgen_llvm::Value> results;
  ASSERT_TRUE(kernel.inline_loop(trip,
                                 carry_loop_layout(),
                                 16,
                                 0,
                                 1,
                                 {kernel.constant(8, 0), kernel.input(0), kernel.constant(16, 0)},
                                 results,
                                 error))
      << error;
  ASSERT_TRUE(kernel.add_state_output(1, 1, results[0], {}, error)) << error;
  const auto shape = run_reverse_kernel(kernel, "unrolled_reverse", reverse16);
  EXPECT_EQ(shape.full + shape.disabled, 0u);
  EXPECT_EQ(shape.phis, 0u);
}

// One trip of a recurrence LLVM can neither vectorize nor fold away:
// rotl16(acc, 1) ^ x#[i % 16]. A rolled loop of it stays a loop.
Cgen_llvm::Inline_body rotate_trip(std::string& error) {
  const std::vector<std::pair<uint32_t, bool>> ports{
      { 8, true},
      {16, true},
      {16, true},
  };
  Cgen_llvm  body("rotate_trip", ports);
  const auto acc = body.input(2);
  const auto rot = body.binary(Cgen_llvm::Binary_op::bit_or,
                               body.binary(Cgen_llvm::Binary_op::shl, acc, body.constant(16, 1), 16, true),
                               body.binary(Cgen_llvm::Binary_op::lshr, acc, body.constant(16, 15), 16, true),
                               16,
                               true);
  const auto index
      = body.binary(Cgen_llvm::Binary_op::bit_and, body.resize(body.input(0), 16, true), body.constant(16, 15), 16, true);
  const auto bit = body.binary(Cgen_llvm::Binary_op::bit_and,
                               body.binary(Cgen_llvm::Binary_op::lshr, body.input(1), index, 16, true),
                               body.constant(16, 1),
                               16,
                               true);
  EXPECT_TRUE(body.add_output(0, body.binary(Cgen_llvm::Binary_op::bit_xor, rot, bit, 16, true), error)) << error;
  return {body.sharing_key(error), ports, {{16, true}}, false};
}

uint16_t rotl16(uint16_t x) { return static_cast<uint16_t>((x << 1) | (x >> 15)); }

TEST(CgenLlvm, EmbeddedLoopStaysRolledPastTheTripLimit) {
  std::string error;
  const auto  trip = rotate_trip(error);
  ASSERT_FALSE(trip.bitcode.empty()) << error;
  Cgen_llvm                     kernel("rolled_rotate", Cgen_llvm::State_layout{2, {{0, 16, true}}});
  std::vector<Cgen_llvm::Value> results;
  // 300 trips: far more than any unroll replicates (the 8-bit index wraps).
  ASSERT_TRUE(kernel.inline_loop(trip,
                                 carry_loop_layout(),
                                 300,
                                 0,
                                 1,
                                 {kernel.constant(8, 0), kernel.input(0), kernel.constant(16, 0)},
                                 results,
                                 error))
      << error;
  ASSERT_TRUE(kernel.add_state_output(1, 1, results[0], {}, error)) << error;
  const auto shape = run_reverse_kernel(kernel, "rolled_rotate", [](uint16_t x) {
    uint16_t acc = 0;
    for (unsigned ordinal = 0; ordinal < 300; ++ordinal) {
      acc = static_cast<uint16_t>(rotl16(acc) ^ ((x >> ((ordinal & 255) & 15)) & 1));
    }
    return acc;
  });
  EXPECT_EQ(shape.disabled, 1u);
  EXPECT_EQ(shape.full, 0u);
}

TEST(CgenLlvm, NestedEmbeddedLoopsUnrollOnlyTheInner) {
  // middle(j, x, acc) = rotl16(acc, 1) ^ reverse16(x ^ j) ^ reverse16(x + j),
  // each 16-trip reversal embedded (and unrolled: an innermost loop with a
  // small footprint). The outer loop embeds loops, so it stays rolled at any
  // trip count, even 2 (user ruling 2026-11-07: code footprint saturates the
  // instruction cache and predictors on large tests).
  std::string error;
  const auto  trip = bit_reverse_trip(error);
  ASSERT_FALSE(trip.bitcode.empty()) << error;
  const std::vector<std::pair<uint32_t, bool>> ports{
      { 8, true},
      {16, true},
      {16, true},
  };
  Cgen_llvm  middle("middle", ports);
  const auto j     = middle.resize(middle.input(0), 16, true);
  const auto keys  = std::array{middle.binary(Cgen_llvm::Binary_op::bit_xor, middle.input(1), j, 16, true),
                                middle.binary(Cgen_llvm::Binary_op::add, middle.input(1), j, 16, true)};
  const auto acc   = middle.input(2);
  auto       mixed = middle.binary(Cgen_llvm::Binary_op::bit_or,
                                   middle.binary(Cgen_llvm::Binary_op::shl, acc, middle.constant(16, 1), 16, true),
                                   middle.binary(Cgen_llvm::Binary_op::lshr, acc, middle.constant(16, 15), 16, true),
                                   16,
                                   true);
  for (const auto& key : keys) {
    std::vector<Cgen_llvm::Value> reversed;
    ASSERT_TRUE(middle.inline_loop(trip,
                                   carry_loop_layout(),
                                   16,
                                   0,
                                   1,
                                   {middle.constant(8, 0), key, middle.constant(16, 0)},
                                   reversed,
                                   error))
        << error;
    mixed = middle.binary(Cgen_llvm::Binary_op::bit_xor, mixed, reversed[0], 16, true);
  }
  ASSERT_TRUE(middle.add_output(0, mixed, error)) << error;
  const Cgen_llvm::Inline_body body{middle.sharing_key(error), ports, {{16, true}}, false};
  ASSERT_FALSE(body.bitcode.empty()) << error;
  for (const uint64_t outer : {2u, 64u}) {
    const std::string             name = "nested_reverse_" + std::to_string(outer);
    Cgen_llvm                     kernel(name, Cgen_llvm::State_layout{2, {{0, 16, true}}});
    std::vector<Cgen_llvm::Value> results;
    ASSERT_TRUE(kernel.inline_loop(body,
                                   carry_loop_layout(),
                                   outer,
                                   0,
                                   1,
                                   {kernel.constant(8, 0), kernel.input(0), kernel.constant(16, 0)},
                                   results,
                                   error))
        << error;
    ASSERT_TRUE(kernel.add_state_output(1, 1, results[0], {}, error)) << error;
    const auto shape = run_reverse_kernel(kernel, name, [outer](uint16_t x) {
      uint16_t expected = 0;
      for (uint16_t index = 0; index < outer; ++index) {
        expected = static_cast<uint16_t>(rotl16(expected) ^ reverse16(static_cast<uint16_t>(x ^ index))
                                         ^ reverse16(static_cast<uint16_t>(x + index)));
      }
      return expected;
    });
    EXPECT_EQ(shape.full, 0u) << outer;      // the inner loops always unroll
    EXPECT_EQ(shape.disabled, 1u) << outer;  // the outer loop never unrolls
  }
}

TEST(CgenLlvm, HotmuxOverlapAndMuxSelectorPastTheArmsNeverTrap) {
  // Run-time contract violations simulate (first active arm; X read as 0)
  // instead of reaching a trap that kills the driver with SIGILL.
  Cgen_llvm   kernel("no_traps",
                     Cgen_llvm::State_layout{
                         5,
                         {{0, 1, true}, {0, 1, true, 1}, {0, 2, true, 2}, {1, 8, true}, {2, 8, true}}
  });
  std::string error;
  const auto  p = kernel.input(0), q = kernel.input(1), sel = kernel.input(2), a = kernel.input(3), b = kernel.input(4);
  const auto  c = kernel.constant(8, 7);
  ASSERT_TRUE(kernel.add_state_output(3, 3, kernel.hotmux({p, a, q, b, c}, 8, true), {}, error)) << error;
  ASSERT_TRUE(kernel.add_state_output(4, 4, kernel.indexed_mux(sel, {a, b, c}, 8, true), {}, error)) << error;
  const auto path = std::filesystem::temp_directory_path() / "livehd-no-traps.bc";
  ASSERT_TRUE(kernel.write_bitcode(path.string(), error, false)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(path.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  for (const auto& block : *(*module)->getFunction("no_traps")) {
    for (const auto& instruction : block) {
      EXPECT_FALSE(llvm::isa<llvm::UnreachableInst>(instruction));
      if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        EXPECT_NE(call->getIntrinsicID(), llvm::Intrinsic::trap);
      }
    }
  }
  const auto object = path.string() + ".o";
  ASSERT_TRUE(kernel.write_object(object, error, false)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(object, error)) << error;
  const auto run = objects.lookup("no_traps", error);
  ASSERT_NE(run, nullptr) << error;
  for (uint64_t control = 0; control < 32; ++control) {  // p, q, sel in bits 0..3
    uint64_t       state[5] = {control, 0x11, 0x22, 0xdead, 0xdead};
    const uint64_t pv = control & 1, qv = (control >> 1) & 1, sv = (control >> 2) & 3;
    run(state, nullptr);
    EXPECT_EQ(state[3], pv ? 0x11u : qv ? 0x22u : 7u) << control;  // both set: the FIRST arm
    EXPECT_EQ(state[4], sv == 0 ? 0x11u : sv == 1 ? 0x22u : sv == 2 ? 7u : 0u) << control;
  }
  std::filesystem::remove(path);
  std::filesystem::remove(object);
}

TEST(CgenLlvm, SharedKernelBindsDifferingConstantsAndFoldsInvariantOnes) {
  const auto                             path = std::filesystem::temp_directory_path() / "livehd-shared-bound-consts.o";
  std::vector<Cgen_llvm::Kernel_binding> instances(4);
  std::string                            shape, error;
  for (size_t n = 0; n < instances.size(); ++n) {
    const size_t base = 16 * n;
    Cgen_llvm    kernel("tile_const" + std::to_string(n),
                        Cgen_llvm::State_layout{
                            128,
                            {{base, 32, true}, {base + 1, 96, true}}
    });
    // n == 0 uses 0 on purpose: an ordinary ConstantInt(0) would fold `x + 0` away
    // in instance 0 while keeping `add` in instances 1..3.
    const auto   x         = kernel.input(0);
    const auto   tile_id   = kernel.bind_constant(32, n == 0 ? 0 : 0x100u * n, true);
    const auto   invariant = kernel.bind_constant(32, 0x5a5a5a5au, true);
    const auto   sum       = kernel.binary(Cgen_llvm::Binary_op::add, x, tile_id, 32, true);
    const auto   mixed     = kernel.binary(Cgen_llvm::Binary_op::bit_xor, sum, invariant, 32, true);

    // Also bind a multi-word (>64-bit) constant after a loop splits the entry block.
    Cgen_llvm::Value              idx;
    std::vector<Cgen_llvm::Value> phis, finals;
    ASSERT_TRUE(kernel.loop_begin(2, 0, 4, {mixed}, idx, phis));
    const auto loop_bias = kernel.bind_constant(32, 7 + n, true);
    const auto step      = kernel.binary(Cgen_llvm::Binary_op::add, phis[0], loop_bias, 32, true);
    ASSERT_TRUE(kernel.loop_end({step}, finals));

    const auto wide_in   = kernel.input(1);
    const auto wide_mask = kernel.bind_constant_words(96, {0x1111111111111111ull + n, 0x22222222ull + 3 * n}, true);
    const auto wide_out  = kernel.binary(Cgen_llvm::Binary_op::bit_xor, wide_in, wide_mask, 96, true);

    const std::vector<Cgen_llvm::Dirty_mask> dirty{
        {127, uint64_t{1} << n}
    };
    ASSERT_TRUE(kernel.add_state_output(base + 4, base + 4, finals[0], dirty, error)) << error;
    ASSERT_TRUE(kernel.add_state_output(base + 6, base + 6, wide_out, dirty, error)) << error;

    std::string code;
    ASSERT_TRUE(kernel.encode_kernel(code, instances[n], error)) << error;
    if (n == 0) {
      shape = std::move(code);
    } else {
      ASSERT_EQ(code, shape);
    }
  }

  size_t count = 0;
  ASSERT_TRUE(Cgen_llvm::write_kernel_group(shape, instances, path.string(), {}, false, count, error)) << error;
  EXPECT_GT(count, 0u);

  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(path.string(), error)) << error;
  std::vector<uint64_t> state(128, 0);
  for (size_t n = 0; n < instances.size(); ++n) {
    const size_t base = 16 * n;
    state[base]       = 0x12345600ull + n;
    state[base + 1]   = 0xabcdef0123456789ull;
    state[base + 2]   = 0x0000fedcba98ull;
  }
  for (size_t n = 0; n < instances.size(); ++n) {
    const auto fn = objects.lookup(instances[n].name, error);
    ASSERT_NE(fn, nullptr) << error;
    fn(state.data(), nullptr);
    const size_t   base     = 16 * n;
    const uint32_t id_c     = n == 0 ? 0u : static_cast<uint32_t>(0x100u * n);
    const uint32_t init_val = (static_cast<uint32_t>(state[base]) + id_c) ^ 0x5a5a5a5au;
    const uint32_t exp32    = init_val + 2u * static_cast<uint32_t>(7 + n);
    EXPECT_EQ(state[base + 4], exp32) << n;
    EXPECT_EQ(state[base + 6], state[base + 1] ^ (0x1111111111111111ull + n)) << n;
    EXPECT_EQ(state[base + 7], (state[base + 2] ^ (0x22222222ull + 3 * n)) & 0xffffffffull) << n;
    EXPECT_NE(state[127] & (uint64_t{1} << n), 0ull) << n;
  }
  std::filesystem::remove(path);
}

// mixed_soc (2026-11-29): `lhd sim --setup-only` overflowed the 8 MB stack in LLVM's AggressiveInstCombine
// (optimizeShiftInOrChain recurses once per Or of a one-use chain feeding `icmp ne X, 0`). The chain was the
// per-dirty-group change accumulator: one `acc | diff` per state store, left-deep, as long as the stores sharing a
// group. It is a balanced tree now: its depth must stay logarithmic, and the dirty bit must still be set.
TEST(CgenLlvm, StateChangeAccumulatorIsABalancedOrTree) {
  if constexpr (std::endian::native != std::endian::little) {
    return;
  }
  constexpr size_t n = 300;  // stores sharing one dirty group (the old chain: 299 deep; the tree: 9)
  Cgen_llvm        kernel("change_tree", Cgen_llvm::State_layout{n + 1, {}});
  std::string      error;

  const auto dirty = std::vector<Cgen_llvm::Dirty_mask>(1, Cgen_llvm::Dirty_mask{.word = n, .mask = 1});
  for (size_t i = 0; i < n; ++i) {
    ASSERT_TRUE(kernel.add_state_output(i, i, kernel.constant(16, i + 1), dirty, error)) << error;
  }
  const auto bc = std::filesystem::temp_directory_path() / "livehd-change-tree.bc";
  ASSERT_TRUE(kernel.write_bitcode(bc.string(), error)) << error;
  auto buffer = llvm::MemoryBuffer::getFile(bc.string());
  ASSERT_TRUE(buffer);
  llvm::LLVMContext context;
  auto              module = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
  ASSERT_TRUE(module);
  const auto* function = (*module)->getFunction("change_tree");
  ASSERT_NE(function, nullptr);
  // Longest path of Or instructions (operand to user) anywhere in the function.
  std::unordered_map<const llvm::Value*, size_t> depth;
  size_t                                         deepest = 0;
  for (const auto& block : *function) {
    for (const auto& inst : block) {
      if (inst.getOpcode() != llvm::Instruction::Or) {
        continue;
      }
      size_t d = 1;
      for (const auto& op : inst.operands()) {
        if (const auto it = depth.find(op.get()); it != depth.end()) {
          d = std::max(d, it->second + 1);
        }
      }
      depth[&inst] = d;
      deepest      = std::max(deepest, d);
    }
  }
  EXPECT_LE(deepest, 2 * static_cast<size_t>(std::bit_width(n)) + 4);
  std::filesystem::remove(bc);

  const auto obj = std::filesystem::temp_directory_path() / "livehd-change-tree.o";
  ASSERT_TRUE(kernel.write_object(obj.string(), error)) << error;
  livehd::sim::Native_objects objects;
  ASSERT_TRUE(objects.load(obj.string(), error)) << error;
  auto fn = objects.lookup("change_tree", error);
  ASSERT_NE(fn, nullptr) << error;
  std::vector<uint64_t> state(n + 1, 0);
  for (size_t i = 0; i < n; ++i) {
    state[i] = i + 1;  // every store is a no-op: no change, no dirty bit
  }
  fn(state.data(), nullptr);
  EXPECT_EQ(state[n], 0u);
  state[n / 2] = 0;  // one store changes its word
  fn(state.data(), nullptr);
  EXPECT_EQ(state[n / 2], n / 2 + 1);
  EXPECT_EQ(state[n], 1u);
  std::filesystem::remove(obj);
}
