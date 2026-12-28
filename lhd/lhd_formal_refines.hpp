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
// The relation is on the tokens the unit declares (`token t(...)`). Tokens
// come in at the first point when its valid is one input port and its data
// and tag are inputs; every other point that reads a port is compared as each
// version sees it (its outputs, and the inputs as that version sees them, so
// a point may mix inputs and outputs; a `when` sends a token to one point or
// another, so both are); a point that reads no port is inside the unit. A
// token whose first point takes no tokens in starts inside the unit. A `fluid`
// unit is compared through its fluid ports (`token op(req, resp)`): the
// product gives each version the offered tokens as fluid arguments and drives
// each output's retry. A fluid port no token names is a channel of its own: an
// input's tokens come in on it, an output's stream is compared. Both versions
// see the same environment: a token arrives at the first point when the point's
// `valid` input is 1, with the point's `data` inputs, and stays offered to each
// version until that version takes it (its `retry` allows); every other input,
// the `retry` of the last point included, is the same for both, cycle by cycle.
// The new version refines the old one when it delivers at each such point the
// tokens the old one delivers, in the same order, each at the same cycle or
// later, never before. A token that leaves by tag (`pair=tag`) is compared per
// tag: one arbitrary tag, a register never written, is followed in both
// versions, its tokens in order, either version first, and the order across
// tags is free. A `drop` at a point where tokens leave is an event too: the
// versions drop the same tokens. A burst (`beats`) is one token: its beats in
// order, the last one marked. A `drop` where tokens come in is refused: the
// environment offers a token until each version takes it. A caller that only exchanges tokens with the unit sees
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
// `within` >= 0 adds a bounded response (`formal.refines_within`): each token
// the old version delivers, the new one delivers within `within` cycles in
// which the point's retry is low; cycles the receiver holds retry high do not
// count, so with retry low at least once every K cycles the bound is
// `within`*K cycles, and with retry high forever it says nothing.
[[nodiscard]] Refines_product write_refines_product(const std::string& new_file, const std::string& top, const std::string& old, const std::string& dir,
                                                    int within = -1);

// `formal.refines_context=<caller>`: the caller as it is with the old version
// of `unit` (a copy of the caller's text, with `unit` bound by import to the
// old version and every other lambda it calls to the design file's). Returns
// the copy's file, whose lambda has the caller's name, for write_refines_product.
[[nodiscard]] std::string write_refines_context(const std::string& new_file, const std::string& caller, const std::string& unit, const std::string& old,
                                                const std::string& dir);

}  // namespace lhd
