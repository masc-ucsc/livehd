// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace livehd::liberty {

// Consume complete statements in source order. Group braces may span calls.
// Only allocate output if a declaration or a numeric value needs rewriting.
class Liberty_expressions {
public:
  std::optional<std::string> rewrite(std::string_view text);
  void                       enter(std::string_view group);
  void                       leave();

private:
  enum class Attribute_type { opaque, floating, integer };
  struct Scope {
    std::string                                                   group;
    std::map<std::string, double, std::less<>>                    variables;
    std::map<std::pair<std::string, std::string>, Attribute_type> defined_types;
  };
  std::vector<Scope> scopes_{1};
};

bool voltage_level_attribute(std::string_view group, std::string_view key);

}  // namespace livehd::liberty
