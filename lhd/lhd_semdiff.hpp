// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "eprp_var.hpp"
#include "hhds/graph.hpp"

// How `lhd pass semdiff` lines two designs up before it matches a pair of
// definitions. `lhd tool diff --memory|--register` explains what that match
// left unpaired, so it has to line them up the same way.
namespace lhd {
struct Options;

// Every fluid-flop instance of the two sides becomes one Fflop cell; returns how many.
int collapse_side_fluid_flops(const Options& opts, Eprp_var& ref_var, Eprp_var& impl_var);

// Which definition of --impl a parameter variant of --ref is. A reader numbers
// the variants of a module in source order (`ff`, `ff_p1`), so the instances at
// one path tell, not the names. Holds the modules with variants only.
struct Variant_pairing {
  absl::flat_hash_map<const hhds::Graph*, hhds::Graph*> impl_of;  // null: --impl has none
  absl::flat_hash_map<std::string, bool> paired[2];               // by definition name, of --ref and --impl
  std::vector<std::pair<hhds::Graph*, hhds::Graph*>> one_path;    // the definitions the two sides instantiate at one path
};
// Reads the hierarchy as loaded: call it before dissolve_missing_instances.
Variant_pairing pair_variants(const Options& opts, const Eprp_var& ref_var, const Eprp_var& impl_var);

// Dissolves the instances whose definition the other side lacks, and the
// stateful cell models of --lib, into their callers. The instance the other side
// has at the path of a dissolved variant goes too, whatever its definition pairs
// with: the state of both is then in the callers. Edits the loaded graphs:
// never save them afterwards. Returns the dissolved definitions.
absl::flat_hash_set<std::string> dissolve_missing_instances(const Options& opts, Eprp_var& ref_var, Eprp_var& impl_var, const Variant_pairing& variants);

struct Semdiff_pairing {
  struct Definition {
    std::string name;
    hhds::Graph* ref = nullptr;
    hhds::Graph* impl = nullptr;  // null: only the reference has it
  };
  std::string top;  // the reference top asked for; empty: every shared definition
  std::vector<Definition> definitions;
};

// The definition pairs of the two designs under --top / --ref-top / --impl-top.
// A definition is in one pair at most.
Semdiff_pairing pair_semdiff_definitions(const Options& opts, const Eprp_var& ref_var, const Eprp_var& impl_var,
                                         const absl::flat_hash_set<std::string>& absorbed, const Variant_pairing& variants);

// The `lhd tool diff` command that explains the unpaired state of this run's
// --ref and --impl. Empty: nothing to explain, --quiet, or a side it does not read.
std::string state_diff_command(const Options& opts, bool registers, bool memories);
}  // namespace lhd
