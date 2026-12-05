// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string>

namespace livehd::sim {

enum class Driver_error_kind { usage, missing_file, unsupported, config, internal };

struct Driver_error {
  Driver_error_kind kind;
  std::string       message;
  std::string       hint;
};

}  // namespace livehd::sim
