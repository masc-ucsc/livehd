// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace livehd::color {

// One definition of a hierarchy, for the choice of those that keep one implementation for all their instances.
struct Shared_definition {
  uint64_t size = 0;                                     // of its own nodes
  std::vector<std::pair<uint32_t, uint64_t>> instances;  // another definition and how often this one holds it
  bool kept = false;                                     // has an implementation of its own; the logic of the others is part of what holds them
  bool optional = false;                                 // a kept one that may dissolve
  uint64_t ram_cells = 0;                                // inferred or instantiated SRAMs directly in this definition
};

// A shared implementation is mapped once, and it pays for that. No region, fanout tree or sizing step crosses its ports, and
// its most critical instance decides for the others. A small module that a few larger ones hold is hardly worth that: a copy
// in each of its places adds next to nothing to the logic to map. Dissolve the kept definitions that cost the least, while
// their extra cost stays within `percent` of the design. Discount up to `per_ram` units of bank logic per SRAM
// in each extra copy, including SRAMs in dissolved children. Returns how many definitions dissolved.
size_t dissolve_cheap(std::span<Shared_definition> definitions, unsigned percent, uint64_t per_ram = 0);

}  // namespace livehd::color
