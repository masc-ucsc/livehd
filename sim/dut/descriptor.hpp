// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace livehd::sim {

// <stem>.dut.json's `schema_version` (sim/formats/dut.md). 2: each memory field records its state
// layout, and the file the version of the rule that computed it (`layout_version`).
inline constexpr uint64_t dut_schema_version = 2;

struct Dut_field {
  enum Kind { input, output, reg, memory };

  std::string name;
  uint32_t bits = 0;  // logical lane width for a memory
  size_t word = 0;
  Kind kind = input;
  bool sign = false;
  uint64_t entries = 0;
  int fill = 0;
  std::vector<uint64_t> init;
  bool has_init = false;
  struct {
    std::string path;
    int radix = 0;
  } image;
  std::vector<uint32_t> marks;
  bool pruned = false;
};

struct Dut {
  struct Guard {
    int64_t word = -1;
    uint32_t shift = 0;
    uint32_t width = 0;
    bool neg = false;
  };

  struct Undefined {
    std::string what;
    std::string where;
    size_t word = 0;
    bool fatal = false;
  };

  std::string stem, module;
  size_t words = 0, gate_word = 0, gate_bits = 0;
  std::vector<std::string> edge, fall, settle, objects, clocks;
  std::vector<Guard> edge_guards;
  std::string commit, fall_commit, sim_init;
  int64_t undefined_any_word = -1;
  int64_t checks_on_word = -1;
  std::vector<Undefined> undefined;
  std::vector<Dut_field> fields;

  const Dut_field* find(std::string_view name) const;
  std::vector<std::string> kernel_names() const;
};

// A qualified reference must name a module or its emitted stem. A bare name
// can also refer to a uniquely named entity within the supplied module set.
std::string_view resolve_dut_module(std::span<const std::string> modules, std::string_view reference);

// The stem names one descriptor in the simulator directory. Errors include its path.
std::expected<Dut, std::string> read_dut(const std::filesystem::path& dir, std::string_view stem);
bool write_dut(const std::filesystem::path& dir, const Dut& dut);

}  // namespace livehd::sim
