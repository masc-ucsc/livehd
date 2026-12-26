// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// LiveHD bus-expansion naming standard.
//
// Whenever a pass splits ONE named multi-bit object (a register, a latch, a
// net, a memory) into several named pieces, the pieces are named the way a
// Verilog bit-select / yosys `splitnets` names them:
//
//   bit i of bus `x`                 x[i]          (`id_q` bit 3 -> `id_q[3]`)
//   entry i of memory/array `m`      m[i]
//   bit j of entry i of `m`          m[i][j]       (outermost dimension first)
//   a piece of an already-bracketed  x[2][i]       (append one more dimension;
//   name `x[2]`                                     never rewrite the base)
//
// * The index is the plain decimal bit/entry ordinal, LSB/entry 0 = `[0]`, no
//   sign, no leading zeros, no ranges. For a one-dimensional packed
//   register with nonnegative source bounds use its declared bit index.
// * The hierarchy separator is unchanged: bit 2 of `a.b.q` is `a.b.q[2]`.
// * A one-bit object keeps its plain name -- nothing was expanded.
// * In emitted Verilog the name is an escaped identifier (`\a.b.q[2] `): the
//   brackets are part of ONE identifier, not a select. cgen's get_scaped_name
//   already escapes any name with a non-[A-Za-z0-9_] character.
// * A collision uniquifier (`__dup<N>`, `_cgen<N>`) is not an index and is
//   never spelled with brackets.
//
// Readers (semdiff state pairing, the LEC bit-blast bridge) reconstruct the
// bus from these names with parse_register_piece(). A standard-cell netlist that
// is read back WITH its cell models inlined carries the model's internal state
// element one level down (`x[3].flop_16`, `x[3].IQ`): parse_register_piece accepts
// exactly one such trailing hierarchical segment when asked to. The
// reconstructed correspondence is a hint; every consumer re-verifies it.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace livehd::bus_name {

// `base[index]` -- the name of bit (or entry) `index` of `base`.
[[nodiscard]] std::string piece(std::string_view base, int64_t index);

// Packed bit indices count from the right bound towards the left bound.
// Zero is the ordinary [N-1:0] layout. A negative packed_lsb encodes an
// ascending range, e.g. [6:8] has packed_lsb=-8. Logical offsets stay
// zero-based throughout the IR, including aggregate_bit_offset.
[[nodiscard]] inline int64_t declared_index(int32_t packed_lsb, int64_t ordinal) {
  return packed_lsb < 0 ? -int64_t{packed_lsb} - ordinal : packed_lsb + ordinal;
}
[[nodiscard]] inline int64_t ordinal_of(int32_t packed_lsb, int64_t index) { return packed_lsb < 0 ? -int64_t{packed_lsb} - index : index - packed_lsb; }

// Aliases that document intent at the minting site.
[[nodiscard]] inline std::string bit(std::string_view base, int64_t index) { return piece(base, index); }
[[nodiscard]] inline std::string entry(std::string_view mem, int64_t index) { return piece(mem, index); }
[[nodiscard]] inline std::string entry_bit(std::string_view mem, int64_t entry_index, int64_t bit_index) { return piece(piece(mem, entry_index), bit_index); }

struct Piece {
  std::string_view base;  // everything before the LAST `[<digits>]` group (may itself end in `]`)
  int64_t index = 0;
  std::string_view suffix;  // the trailing cell-model state segment WITHOUT its '.', empty when none
};

// Split a standard per-bit name. `name` must already be free of reader quoting
// (backticks / Verilog's leading backslash). Returns nullopt unless `name` is
// `<base>[<digits>]` (or, with allow_model_suffix, `<base>[<digits>].<seg>`
// where <seg> is a single non-empty segment containing none of `.[]`).
// `separator` is the hierarchy separator in `name`: '.' for a hierarchical
// name, '_' for a key that already flattened '.' to '_' (LEC's
// canon_flop_name, where `x[3].flop_16` reads `x[3]_flop_16`). Either way the
// model segment is everything after the separator that follows the LAST `]`.
[[nodiscard]] std::optional<Piece> parse_bus_piece(std::string_view name, bool allow_model_suffix = false, char separator = '.');

// A declared register bound can span the full nonnegative int32_t range
// even on a short word. Keep the nine-digit limit for ordinary ordinals.
[[nodiscard]] std::optional<Piece> parse_register_piece(std::string_view name, bool allow_model_suffix = false, char separator = '.');

// The register a read-back cell model's state belongs to, for a register that
// was NOT split (a one-bit register keeps its plain name, so its cell reads
// back as `r.flop_16` / `r.IQ`). Returns the owner `r` (a prefix of `name`),
// or nullopt unless `name` is `<owner>.<seg>` with a single non-empty <seg>
// free of `.[]`, or the bare `<owner>__inst`. When the emitted instance collided with a net of the same
// name (typically the output port the register drives), cgen uniquified it as
// `r_cgen<N>` and placement renames it to `r__inst`; that suffix is removed as well.
[[nodiscard]] std::optional<std::string_view> cell_state_owner(std::string_view name);

// cgen emits a stateful Memory through a wrapper instance whose name carries
// the source Memory name hex-encoded byte by byte, `__lhdmem_h<hex>_e` (a plain
// identifier in both Verilog and RTLIL, so a dotted tuple-field name survives
// the round trip). A declaration uniquifier `_<digits>` may follow `_e`. The
// memory's STATE is the wrapper's storage `<inst><separator>data`, or, for an
// inline packed memory, the one register `<inst>_data`.
inline constexpr std::string_view memory_instance_marker = "__lhdmem_h";

struct Memory_storage {
  std::string_view prefix;  // the hierarchy above the wrapper, ending in its separator (may be empty)
  std::string source;       // the decoded source Memory name
};

// Decode a cgen memory STATE name (either storage spelling above) back to the
// source Memory it realizes; nullopt for any other name. `separator` is the
// hierarchy separator in `name`, as in parse_bus_piece.
[[nodiscard]] std::optional<Memory_storage> parse_memory_storage(std::string_view name, char separator = '.');

// A name BELOW a cgen memory wrapper (`<prefix>__lhdmem_h<hex>_e<separator><rest>`, e.g. the storage cells
// `..._e._mem[3][5]` of a memory lowered to registers) with the wrapper replaced by the source Memory name it
// encodes: `<prefix><source><separator><rest>`. nullopt for any other name, the wrapper's own state included
// (parse_memory_storage answers that one).
[[nodiscard]] std::optional<std::string> decode_memory_instance(std::string_view name, char separator = '.');

}  // namespace livehd::bus_name
