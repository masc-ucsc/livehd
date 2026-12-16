// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <optional>
#include <string>

#include "backwire.hpp"
#include "inou/lefdef/physical.hpp"
#include "pass/place/technology_rc.hpp"

namespace livehd::bsyn {
using Ware_stretch = std::map<std::string, double, std::less<>>;
// The per-technology inputs of Wire_fit and optional local corrections.
struct Wire_profile {
  Wire_fit fit;
  std::string pin_layer, lower, upper;  // the signal pair is lower and upper
  std::string source;                   // "derived", or the external file
  Ware_stretch ware_stretch;            // Synthesis SPEF only, keyed by generated driver role and fanout class.
};
// Derive from the routing LEF and its RC table: the standard-cell signal pin
// layer is the routing layer most core-cell signal pins use, the signal pair
// the next two routing layers. A pair layer the RC file does not characterize
// takes the nearest characterized layer of the same pitch, else the nearest
// one; without any characterized layer, both take `uniform` (ohm/um, fF/um)
// when given. nullopt (reason in `why`) without a pin layer, a pair, or RC.
std::optional<Wire_profile> derive_wire_profile(const physical::Technology& tech, const placement::Route_technology_rc& rc, std::string* why,
                                                std::optional<placement::Layer_rc> uniform = std::nullopt);
// An external fit: a JSON object whose members override `base` by name
// (wire_fit_json lists them). `complete` tells whether it gives every
// per-technology input, so that nothing needs deriving. Throws on a file that
// cannot be read or parsed, an unknown member, or a negative or non-finite
// value.
Wire_fit read_wire_fit(const std::string& path, const Wire_fit& base, bool* complete, Ware_stretch* ware = nullptr);
// Every member read_wire_fit accepts, in its units.
std::string wire_fit_json(const Wire_profile& profile);
}  // namespace livehd::bsyn
