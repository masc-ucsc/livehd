// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

// How alike two state names are. A guess for the user to check, never a
// correspondence: `lhd lec` suggests pairs with it, `lhd tool diff` candidates.
namespace lhd {

// A state name's token sets (leaf name, full path), sorted and without
// repetition. Built once per cell: a pairing scores many pairs.
struct State_name_tokens {
  std::vector<std::string> leaf, full;

  explicit State_name_tokens(std::string_view name) {
    const auto dot = name.rfind('.');
    leaf = tokens(dot == std::string_view::npos ? name : name.substr(dot + 1));
    full = tokens(name);
  }

private:
  static std::vector<std::string> tokens(std::string_view name) {
    std::vector<std::string> out;
    std::string cur;
    const auto flush = [&] {
      // Register-naming noise carries no correspondence evidence.
      if (!cur.empty() && cur != "q" && cur != "d" && cur != "r" && cur != "reg" && cur != "ff") {
        out.push_back(cur);
      }
      cur.clear();
    };
    for (const char c : name) {
      if (c == '_' || c == '.' || c == '[' || c == ']') {
        flush();
      } else {
        cur.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      }
    }
    flush();
    std::ranges::sort(out);
    out.erase(std::ranges::unique(out).begin(), out.end());
    return out;
  }
};

// The leaf name decides; the full path only breaks ties.
inline double state_name_score(const State_name_tokens& a, const State_name_tokens& b) {
  const auto jaccard = [](const std::vector<std::string>& x, const std::vector<std::string>& y) {
    if (x.empty() || y.empty()) {
      return 0.0;
    }
    size_t inter = 0;
    for (auto i = x.begin(), j = y.begin(); i != x.end() && j != y.end();) {
      if (const int order = i->compare(*j); order == 0) {
        ++inter, ++i, ++j;
      } else {
        order < 0 ? ++i : ++j;
      }
    }
    return static_cast<double>(inter) / static_cast<double>(x.size() + y.size() - inter);
  };
  return jaccard(a.leaf, b.leaf) + 0.01 * jaccard(a.full, b.full);
}
}  // namespace lhd
