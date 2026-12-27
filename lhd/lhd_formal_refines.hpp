// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string>
#include <vector>

namespace lhd {

// `lhd formal verify new.prp --top U --set formal.refines=<old>`: does the new
// version of a unit refine the old one? `<old>` is a file with the old version
// of the same lambda (the old revision of the file), or the name of another
// lambda of the design file with the same ports.
//
// The relation is on the tokens the unit declares (`token t(...)`): its first
// point is where tokens come in, its last point where they leave. Both versions
// see the same environment: a token arrives at the first point when the point's
// `valid` input is 1, with the point's `data` inputs, and stays offered to each
// version until that version takes it (its `retry` allows); every other input,
// the `retry` of the last point included, is the same for both, cycle by cycle.
// The new version refines the old one when it delivers at the last point the
// tokens the old one delivers, in the same order, each at the same cycle or
// later, never before. A caller that only exchanges tokens with the unit sees
// no difference; a caller that looks at when the unit takes a token (an
// arbiter that grants by `retry`) may: check the caller with this mode too.
//
// It is checked on a product unit, written as Pyrope beside the run: both
// versions, per token a queue of the tokens that arrived and that a version
// did not take yet, a queue of the tokens the old version delivered and the
// new one did not yet, an `assert` (`refines.<t>`) that a token the new version
// delivers is the oldest one of that queue, and one (`refines.<t>.lag`) that
// the queue never overflows. An `assume_nocheck` keeps at most `max` arrived
// tokens untaken (the token's `::[max=N]`, 8 by default, as the token models of
// the goals). `lhd formal verify` then proves the product, or finds a
// counterexample trace, as any other unit.
struct Refines_product {
  std::string file;                // the product unit's source
  std::string top;                 // its lambda
  std::string old_unit;            // `file.lambda` of the old version
  std::string coupling;            // how the two versions are driven, in words
  std::vector<std::string> goals;  // one per token
};

// Writes the product of the old and new versions of `top` (a lambda of
// `new_file`) to `dir`. Throws Lhd_error when the two do not have the same
// ports, or when a token has a point that cannot be compared.
[[nodiscard]] Refines_product write_refines_product(const std::string& new_file, const std::string& top, const std::string& old, const std::string& dir);

}  // namespace lhd
