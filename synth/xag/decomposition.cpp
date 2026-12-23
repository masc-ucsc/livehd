// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "decomposition.hpp"

#include <bit>
#include <map>

namespace livehd::xag {

Decomposition decompose_function(const Truth_table& function, uint32_t bound_mask, uint32_t max_top_inputs, Budget& work) {
  Decomposition out;
  if (!valid_truth_table(function) || function.inputs < 2 || bound_mask == 0 || bound_mask >= (1U << function.inputs) - 1 || max_top_inputs == 0
      || max_top_inputs > max_logical_inputs) {
    return out;
  }
  out.status = Status::search_exhausted;
  for (uint32_t i = 0; i < function.inputs; ++i) {
    (bound_mask & (1U << i) ? out.bound : out.free).push_back(i);
  }
  if (out.free.size() >= max_top_inputs) {
    out.status = Status::unsupported;
    return out;
  }
  const auto nb = 1U << out.bound.size(), nr = 1U << out.free.size();
  if (!work.spend(uint64_t{nb} * (out.bound.size() + 1) + uint64_t{nr} * (out.free.size() + 1))) {
    return out;
  }
  const auto expand = [](uint32_t value, const std::vector<uint32_t>& positions) {
    uint32_t result = 0;
    for (uint32_t i = 0; i < positions.size(); ++i) {
      result |= ((value >> i) & 1) << positions[i];
    }
    return result;
  };
  std::vector<uint32_t> bound(nb), free(nr), codes(nb);
  for (uint32_t b = 0; b < nb; ++b) {
    bound[b] = expand(b, out.bound);
  }
  for (uint32_t r = 0; r < nr; ++r) {
    free[r] = expand(r, out.free);
  }
  std::map<std::vector<uint64_t>, uint32_t> classes;
  std::vector<uint32_t> representatives;
  const auto max_classes = 1U << (max_top_inputs - out.free.size());
  for (uint32_t b = 0; b < nb; ++b) {
    const auto words = (nr + 63) / 64;
    if (!work.spend(nr + uint64_t{words} * (2 * std::bit_width(classes.size() + 1) + 1))) {
      return out;
    }
    std::vector<uint64_t> signature(words);
    for (uint32_t r = 0; r < nr; ++r) {
      signature[r / 64] |= uint64_t{function.get(bound[b] | free[r])} << (r % 64);
    }
    auto [it, inserted] = classes.try_emplace(std::move(signature), classes.size());
    if (inserted) {
      if (classes.size() > max_classes) {
        out.status = Status::unsupported;
        return out;
      }
      representatives.push_back(b);
    }
    codes[b] = it->second;
  }
  const auto bits = static_cast<uint32_t>(std::bit_width(classes.size() - 1));
  if (bits == 0) {
    // No bound-variable dependence: ordinary support reduction handles this.
    out.status = Status::unsupported;
    return out;
  }
  if (!work.spend(uint64_t{nb} * bits + 2 * (uint64_t{1} << (bits + out.free.size())))) {
    return out;
  }
  out.divisors.assign(bits, Truth_table(static_cast<uint32_t>(out.bound.size())));
  for (uint32_t b = 0; b < nb; ++b) {
    for (uint32_t bit = 0; bit < bits; ++bit) {
      out.divisors[bit].set(b, (codes[b] >> bit) & 1);
    }
  }
  out.top = out.top_care = Truth_table(bits + static_cast<uint32_t>(out.free.size()));
  for (uint32_t code = 0; code < representatives.size(); ++code) {
    for (uint32_t r = 0; r < nr; ++r) {
      out.top.set(code | (r << bits), function.get(bound[representatives[code]] | free[r]));
      out.top_care.set(code | (r << bits), true);
    }
  }
  out.status = Status::feasible;
  return out;
}
}  // namespace livehd::xag
