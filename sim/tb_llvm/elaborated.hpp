// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "descriptor.hpp"
#include "lnast.hpp"

namespace livehd::sim::tb_llvm {

struct Elaborated_request {
  std::span<const std::shared_ptr<Lnast>> roots;
  std::span<const Dut>                   duts;
  std::filesystem::path                  directory;
  std::optional<uint64_t>                cache_salt;
  bool                                  dump_bitcode = false;
  bool                                  emit_trace = false;
  bool                                  eval_counts = false;
  bool                                  use_profile = false;
  std::string_view                       source_file = {};
};

struct Elaboration_error {
  livehd::diag::Span span;
  std::string       message;
  std::string_view  code = "testbench-lowering";
  std::string_view  category = "unsupported";
};

struct Test_dut_binding {
  std::string              name;
  std::string              artifact;
  Lnast_nid                declaration;
  std::vector<std::string> observed_fields;
};

// Identify required artifacts and retain observed cells before DUT pruning.
std::expected<std::vector<Test_dut_binding>, Elaboration_error> test_dut_bindings(const Lnast& root);

// Emit native objects from elaborated test roots alone. The source path in a
// root's locations is carried into diagnostics and never opened by the emitter.
std::expected<void, Elaboration_error> emit_elaborated(const Elaborated_request& request);

}  // namespace livehd::sim::tb_llvm
