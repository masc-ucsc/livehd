// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "cgen_verilog.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/strings/ascii.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "bench.hpp"
#include "bit_facts.hpp"
#include "diag.hpp"  // //core — combinational-loop diagnostic
#include "file_name.hpp"
#include "hhds/attrs/name.hpp"
#include "hhds/attrs/srcid.hpp"
#include "hhds/graph.hpp"
#include "iassert.hpp"
#include "mask_eval.hpp"
#include "memory_ports.hpp"
#include "node_util.hpp"  // //graph:graph — livehd::graph_util::* helpers
#include "release_pair.hpp"
#include "sim_program.hpp"
#include "split_selfref.hpp"  // //graph — pure-comb hierarchy false-loop repair
#include "str_tools.hpp"
#include "width_validation.hpp"
// pass.hpp pulls in the diag reporting surface (livehd::diag) and Pass::info.
#include "pass.hpp"
// hlop's Dlop is the Dlop representation; we deserialize node-level
// const-value strings via Dlop::unserialize.
#include "hlop/dlop.hpp"

using livehd::graph_util::bits_of;
using livehd::graph_util::color_of;
using livehd::graph_util::debug_name;
using livehd::graph_util::default_instance_name;
using livehd::graph_util::has_color;
using livehd::graph_util::is_graph_input_pin;
using livehd::graph_util::is_graph_output_pin;
using livehd::graph_util::is_type_flop;
using livehd::graph_util::is_type_register;
using livehd::graph_util::is_type_sub;
using livehd::graph_util::is_unsign;
using livehd::graph_util::node_name_of;
using livehd::graph_util::pin_name_of;
using livehd::graph_util::type_op_of;
using livehd::graph_util::wire_name;

namespace {

using livehd::graph_util::const_of;

// A graph-boundary mask can remain to preserve a declared port width even
// when it changes no value. Emit that identity without an intermediate net.
bool unsigned_mask_identity(const hhds::Node_class& node) {
  auto a = livehd::graph_util::get_driver_of_sink_name(node, "a");
  const auto m = livehd::graph_util::bit_range(node);
  if (a.is_invalid() || a.is_const() || !is_unsign(a) || bits_of(a) <= 0 || !m.has_value()) {
    return false;
  }
  return m->first == 0 && m->second >= bits_of(a) && bits_of(node.get_driver_pin(0)) == bits_of(a);
}

// The bits that a Get_mask/Set_mask selects. Verilog has no spelling for a node
// whose positions are not constants inside the largest supported width.
std::pair<int, int> constant_range(const hhds::Node_class& node) {
  const auto range = livehd::graph_util::bit_range(node);
  if (!range) {
    livehd::diag::err("inou.cgen", "bit-range-malformed", "internal")
        .msg("a {} node has no constant bit range", Ntype::get_name(livehd::graph_util::type_op_of(node)))
        .fatal();
  }
  return *range;
}

// Does get_expression fold this (undeclared, non-constant) driver's text into
// its reader? Anything else is read by its wire name.
bool expression_inlines(const hhds::Pin_class& pin) {
  if (pin.is_invalid()) {
    return false;
  }
  const auto node = pin.get_master_node();
  if (node.is_invalid()) {
    return false;
  }
  switch (type_op_of(node)) {
    case Ntype_op::Get_mask: return unsigned_mask_identity(node);
    case Ntype_op::Sum     :
    case Ntype_op::Rxor    :
    case Ntype_op::Popcount:
    case Ntype_op::Ror     :
    case Ntype_op::Div     :
    case Ntype_op::Rem     :
    case Ntype_op::Not     :
    case Ntype_op::LT      :
    case Ntype_op::GT      :
    case Ntype_op::SHL     :
    case Ntype_op::SRA     :
    case Ntype_op::Mult    :
    case Ntype_op::And     :
    case Ntype_op::Or      :
    case Ntype_op::Xor     :
    case Ntype_op::Concat  :
    case Ntype_op::EQ      : return true;
    default                : return false;
  }
}

// Emit a constant as Verilog. hlop's Dlop::to_verilog() formats a NEGATIVE
// value as its bare magnitude ("{n}'sh{mag}", dropping the sign), so it
// re-reads as +mag (e.g. -6 -> "4'sh6" == +6, a silent miscompile that broke
// signed mux arms / reset values). Re-emit a known negative as its
// two's-complement hex at the declared width so the bit pattern round-trips
// through a Verilog re-read.
template <typename C>
std::string const_to_verilog(const C& c, int width, bool unsign);

template <typename C>
std::string const_to_verilog(const C& c) {
  if (c.is_numeric() && c.is_negative() && !c.has_unknowns() && !c.is_just_i64()) {
    return const_to_verilog(c, c.get_signed_bits(), false);
  }
  if (c.is_negative() && !c.has_unknowns() && c.is_just_i64()) {
    int nbits = c.get_signed_bits();
    if (nbits < 1) {
      nbits = 1;
    }
    uint64_t tc = static_cast<uint64_t>(c.to_just_i64());
    if (nbits < 64) {
      tc &= (uint64_t{1} << nbits) - 1;
    }
    return absl::StrCat(nbits, "'sh", absl::Hex(tc));
  }
  // Dlop prints an unknown bit as '?'. In an ordinary Verilog
  // number that means high impedance (Z), introducing a resolved
  // driver even on a local mux temporary. Emit a four-state X.
  auto text = c.to_verilog();
  if (c.is_numeric() && c.has_unknowns()) {
    std::replace(text.begin(), text.end(), '?', 'x');
  }
  return text;
}

// Emit an integer constant in the receiving sink's literal width and sign.
// This avoids preserving Dlop's own signed carrier width at a typed boundary
// (for example a boolean clock/reset constant becoming 2 bits).
template <typename C>
std::string const_to_verilog(const C& c, int width, bool unsign) {
  if (width <= 0 || !c.is_numeric()) {  // a Boolean const is the u1 `1`/`0`
    return const_to_verilog(c);
  }
  // Keep the common known-integer spelling compact. Besides producing cleaner
  // RTL, hex materially reduces generated source size for wide constants while
  // the explicit width/sign still provides the exact sink context.
  //
  // ONLY up to 64 bits: a sized Verilog literal is ZERO-extended to its declared
  // width, so spelling a 65-bit sink as `65'sh<64-bit two's complement>` turns
  // -1 into +2^64-1 (and a whole-array memory `update`/`initial` bus is routinely
  // size*bits wide). Past 64 bits fall through to the bit spelling, which
  // extends explicitly.
  if (!c.has_unknowns() && c.is_just_i64() && width <= 64) {
    uint64_t value = static_cast<uint64_t>(c.to_just_i64());
    if (width < 64) {
      value &= (uint64_t{1} << width) - 1;
    }
    return absl::StrCat(width, unsign ? "'h" : "'sh", absl::Hex(value));
  }
  // Past 64 bits a NON-NEGATIVE known value is still exact in hex: the zero
  // extension a sized literal gets IS that value's extension. Only the value's
  // own bits are spelled (cut at `width`, as the bit spelling truncates), so the
  // text is O(value) instead of O(width). The bit spelling made a small
  // constant in a wide context cost its whole context width: a rolled loop's
  // runtime-position bit write `(1 << pos) - 1` sized its `1` at the mask width
  // on every write, K writes of an O(K)-bit literal (quadratic Verilog, 17 MB
  // for an 8-iteration loop writing 1024 bits per iteration).
  if (!c.has_unknowns() && !c.is_negative()) {
    const int nbits = std::min(width, std::max(1, static_cast<int>(c.get_signed_bits()) - 1));
    std::string hex;
    hex.reserve(static_cast<size_t>((nbits + 3) / 4));
    for (int d = (nbits + 3) / 4 - 1; d >= 0; --d) {
      int nibble = 0;
      for (int b = 3; b >= 0; --b) {
        const int pos = 4 * d + b;
        nibble = (nibble << 1) | ((pos < nbits && c.bit_test(pos)) ? 1 : 0);
      }
      hex.push_back("0123456789abcdef"[nibble]);
    }
    return absl::StrCat(width, unsign ? "'h" : "'sh", hex);
  }
  std::string bits;
  bits.reserve(static_cast<size_t>(width));
  const int source_bits = std::max(1, static_cast<int>(c.get_signed_bits()));
  // Above the value's own two's-complement width the pattern is its SIGN, for
  // an unsigned sink too: assigning a negative constant to a wider bus is a
  // two's-complement truncation, which is exactly what the hex path above emits
  // (`-1` at width 3 is `3'h7`). Zero-filling here instead made the two
  // spellings of the same constant disagree.
  const bool negative = c.is_negative();
  for (int i = width - 1; i >= 0; --i) {
    if (c.unknown_bit_test(i)) {
      bits.push_back('x');
    } else if (i >= source_bits) {
      bits.push_back(negative ? '1' : '0');
    } else {
      bits.push_back(c.bit_test(i) ? '1' : '0');
    }
  }
  return absl::StrCat(width, unsign ? "'b" : "'sb", bits);
}

}  // namespace

Cgen_verilog::Cgen_verilog(std::string_view _odir, bool _srcmap, const absl::flat_hash_map<std::string, std::string>* _flat_names, bool _pads)
    : odir(_odir), srcmap(_srcmap), pads_(_pads), nrunning(0), flat_names_(_flat_names) {
  static std::once_flag init_once;
  std::call_once(init_once, [] {
    // Full Verilog-2005 (IEEE 1364) + SystemVerilog (IEEE 1800-2017, Annex B)
    // reserved word set. A Pyrope signal/port/instance name that collides with
    // any of these MUST be emitted as an escaped identifier (`\name `), or
    // yosys / iverilog -g2012 / verilator reject the netlist (e.g. a signal
    // named `packed`, `bit`, `type`). get_scaped_name() consults this set.
    reserved_keyword.insert({
        "accept_on",
        "alias",
        "always",
        "always_comb",
        "always_ff",
        "always_latch",
        "and",
        "assert",
        "assign",
        "assume",
        "automatic",
        "before",
        "begin",
        "bind",
        "bins",
        "binsof",
        "bit",
        // NOT IEEE: `bool` is an Icarus extension keyword. `iverilog -g2012`
        // rejects a bare `reg [7:0] bool;` (verilator/yosys/slang accept it),
        // and livehd runs iverilog in its emission tests, so escape it too.
        "bool",
        "break",
        "buf",
        "bufif0",
        "bufif1",
        "byte",
        "case",
        "casex",
        "casez",
        "cell",
        "chandle",
        "checker",
        "class",
        "clocking",
        "cmos",
        "config",
        "const",
        "constraint",
        "context",
        "continue",
        "cover",
        "covergroup",
        "coverpoint",
        "cross",
        "deassign",
        "default",
        "defparam",
        "design",
        "disable",
        "dist",
        "do",
        "edge",
        "else",
        "end",
        "endcase",
        "endchecker",
        "endclass",
        "endclocking",
        "endconfig",
        "endfunction",
        "endgenerate",
        "endgroup",
        "endinterface",
        "endmodule",
        "endpackage",
        "endprimitive",
        "endprogram",
        "endproperty",
        "endspecify",
        "endsequence",
        "endtable",
        "endtask",
        "enum",
        "event",
        "eventually",
        "expect",
        "export",
        "extends",
        "extern",
        "final",
        "first_match",
        "for",
        "force",
        "foreach",
        "forever",
        "fork",
        "forkjoin",
        "function",
        "generate",
        "genvar",
        "global",
        "highz0",
        "highz1",
        "if",
        "iff",
        "ifnone",
        "ignore_bins",
        "illegal_bins",
        "implements",
        "implies",
        "import",
        "incdir",
        "include",
        "initial",
        "inout",
        "input",
        "inside",
        "instance",
        "int",
        "integer",
        "interconnect",
        "interface",
        "intersect",
        "join",
        "join_any",
        "join_none",
        "large",
        "let",
        "liblist",
        "library",
        "local",
        "localparam",
        "logic",
        "longint",
        "macromodule",
        "matches",
        "medium",
        "modport",
        "module",
        "nand",
        "negedge",
        "nettype",
        "new",
        "nexttime",
        "nmos",
        "nor",
        "noshowcancelled",
        "not",
        "notif0",
        "notif1",
        "null",
        "or",
        "output",
        "package",
        "packed",
        "parameter",
        "pmos",
        "posedge",
        "primitive",
        "priority",
        "program",
        "property",
        "protected",
        "pull0",
        "pull1",
        "pulldown",
        "pullup",
        "pulsestyle_ondetect",
        "pulsestyle_onevent",
        "pure",
        "rand",
        "randc",
        "randcase",
        "randsequence",
        "rcmos",
        "real",
        "realtime",
        "ref",
        "reg",
        "reject_on",
        "release",
        "repeat",
        "restrict",
        "return",
        "rnmos",
        "rpmos",
        "rtran",
        "rtranif0",
        "rtranif1",
        "s_always",
        "s_eventually",
        "s_nexttime",
        "s_until",
        "s_until_with",
        "scalared",
        "sequence",
        "shortint",
        "shortreal",
        "showcancelled",
        "signed",
        "small",
        "soft",
        "solve",
        "specify",
        "specparam",
        "static",
        "string",
        "strong",
        "strong0",
        "strong1",
        "struct",
        "super",
        "supply0",
        "supply1",
        "sync_accept_on",
        "sync_reject_on",
        "table",
        "tagged",
        "task",
        "this",
        "throughout",
        "time",
        "timeprecision",
        "timeunit",
        "tran",
        "tranif0",
        "tranif1",
        "tri",
        "tri0",
        "tri1",
        "triand",
        "trior",
        "trireg",
        "type",
        "typedef",
        "union",
        "unique",
        "unique0",
        "unsigned",
        "until",
        "until_with",
        "untyped",
        "use",
        "uwire",
        "var",
        "vectored",
        "virtual",
        "void",
        "wait",
        "wait_order",
        "wand",
        "weak",
        "weak0",
        "weak1",
        "while",
        "wildcard",
        "wire",
        "with",
        "within",
        "wor",
        "xnor",
        "xor",
    });
  });
}

std::string Cgen_verilog::pin_wire_name(const hhds::Pin_class& pin) {
  // wire_name resolves graph-IO pins to their declared port name (via
  // pin_name_of) and internal pins to their attr / synthetic name.
  return wire_name(pin);
}

hhds::Pin_class Cgen_verilog::get_driver(const hhds::Pin_class& sink) {
  if (sink.is_invalid()) {
    return {};
  }
  // get_driver_pins() reads the sink's fan-in directly (no Edge_class vector);
  // a sink's fan-in is 0-1 for the vast majority of pins.
  auto drivers = sink.get_driver_pins();
  if (drivers.empty()) {
    return {};
  }
  // Single-driver accessor: correct for max-1-driver sinks (e.g. SRA "a", flop
  // "din"), but a multi-driver port (Sum a/b, bit_or, memory) must read ALL
  // drivers (inp_drivers_of). Assert the caller is not silently dropping fan-in.
  I(drivers.size() == 1);
  return drivers.front();
}

hhds::Pin_class Cgen_verilog::find_sink_pin(const hhds::Node_class& node, std::string_view name) { return livehd::graph_util::find_sink_pin(node, name); }

std::string Cgen_verilog::get_wire_or_const(const hhds::Pin_class& dpin) const {
  auto var_it = pin2var.find(dpin.get_class_index());
  if (var_it != pin2var.end()) {
    return var_it->second;
  }

  if (dpin.is_const()) {
    return const_to_verilog(const_of(dpin));
  }

  return get_scaped_name(pin_wire_name(dpin));
}

std::string Cgen_verilog::get_wire_or_const(const hhds::Pin_class& dpin, int width, bool unsign) const {
  if (dpin.is_const()) {
    return const_to_verilog(const_of(dpin), width, unsign);
  }
  return get_wire_or_const(dpin);
}

// Strip the LNAST backtick wrapper BEFORE anything is appended to a name.
// get_scaped_name() only unwraps quotes that surround the WHOLE string, so
// `StrCat(name, "_o2")` on a quoted name buries the backticks INSIDE the escaped
// identifier (`\`a-b`_o2 `) -- and a backtick inside a Verilog identifier is a
// macro reference: iverilog expands it, so two distinct nets collapse onto the
// same wrong name ("'-b' has already been declared"). memory_instance_name()
// unwrapped by hand for exactly this reason; the derived-net sites now share it.
static std::string_view unquote_prp_name(std::string_view name) {
  if (name.size() >= 2 && name.front() == '`' && name.back() == '`') {
    name.remove_prefix(1);
    name.remove_suffix(1);
  }
  return name;
}

std::string Cgen_verilog::get_scaped_name(std::string_view name) {
  std::string res_name;
  if (name.empty()) {
    return res_name;
  }
  // LNAST backtick-quoted names (`a[0]`) carry the ORIGINAL verilog escaped
  // identifier inside the quotes; strip them before re-escaping.
  name = unquote_prp_name(name);
  if (reserved_keyword.contains(name)) {
    return absl::StrCat("\\", name, " ");
  } else {
    res_name = name;
  }

  for (auto i = 0u; i < res_name.size(); ++i) {
    auto ch = res_name[i];
    if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') {
      return absl::StrCat("\\", res_name, " ");
    }
  }

  return res_name;
}

std::string Cgen_verilog::flat_module_name(std::string_view full) const {
  // Verilog module names are flat: turn the internal hierarchical `file.entity`
  // into a legal, collision-free bare name. The driver's map has the authoritative
  // decision for every co-emitted graph (bare entity when unique, sanitized
  // `file_entity` when two graphs share the entity). A name not in the map (a
  // single-graph emit, or a reference to an external/black-box graph) falls back
  // to the bare entity — the last '.'/'/'-separated component.
  if (flat_names_ != nullptr) {
    if (auto it = flat_names_->find(std::string(full)); it != flat_names_->end()) {
      return it->second;
    }
  }
  auto pos = full.find_last_of("./");
  return std::string(pos == std::string_view::npos ? full : full.substr(pos + 1));
}

int32_t Cgen_verilog::decl_bits_of(const hhds::Pin_class& dpin) const {
  // The width the net was declared with. Width hints are literal for both
  // signed and unsigned nets, so this is uniformly bits_of(). A 1-bit net is
  // declared as a scalar `reg` with no range at all, and a
  //     scalar cannot be indexed ("scalar type cannot be indexed") -- callers
  //     use a 1 here to mean "index-free, emit the bare name".
  // 0 means "no declared net" (a constant or an invalid pin): the caller must
  // fold instead of appending a select to the literal.
  if (dpin.is_invalid() || dpin.is_const()) {
    return 0;
  }
  if (const auto bits = bits_of(dpin); bits != 0) {
    return bits;
  }
  // A graph-IO pin without a `bits` attr is declared with its GraphIO width
  // (create_module_io). Every reader that sizes an operand by its declaration
  // (structural wiring slices by bit, the concat lane code pads a lane to its
  // window) must see that same width instead of reading the port as 1 bit.
  if (const auto it = io_decl_bits_.find(dpin.get_class_index()); it != io_decl_bits_.end()) {
    return it->second;
  }
  return 0;
}

bool Cgen_verilog::operand_reads_signed(const hhds::Pin_class& dpin) {
  // Negative constants read as signed literals. SRA preserves its data's sign;
  // an Or padding with zero preserves the sign only when every data input is
  // signed. Other unsigned operations do not establish a signed value.
  if (dpin.is_invalid()) {
    return false;
  }
  if (dpin.is_const()) {
    return !const_of(dpin).has_unknowns() && const_of(dpin).is_negative();
  }
  if (!is_unsign(dpin)) {
    return true;
  }

  struct Pending_sign {
    hhds::Pin_class pin;
    bool expanded;
  };
  std::vector<Pending_sign> pending{
      {dpin, false}
  };
  absl::flat_hash_set<pin_key_t> active;
  absl::flat_hash_set<pin_key_t> signed_pins;
  while (!pending.empty()) {
    const auto [pin, expanded] = pending.back();
    pending.pop_back();
    if (pin.is_invalid()) {
      return false;
    }
    if (pin.is_const()) {
      if (const_of(pin).has_unknowns() || !const_of(pin).is_negative()) {
        return false;
      }
      continue;
    }
    const auto key = pin.get_class_index();
    if (!is_unsign(pin) || signed_pins.contains(key)) {
      continue;
    }
    if (expanded) {
      active.erase(key);
      signed_pins.insert(key);
      continue;
    }
    if (!active.insert(key).second) {
      return false;  // a cycle cannot establish a signed-value origin
    }
    const auto node = pin.get_master_node();
    if (node.is_invalid()) {
      return false;
    }
    pending.push_back({pin, true});
    if (type_op_of(node) == Ntype_op::SRA) {
      pending.push_back({get_driver(find_sink_pin(node, "a")), false});
    } else if (type_op_of(node) == Ntype_op::Or) {
      bool has_data = false;
      for (const auto& sink : node.inp_sorted_pins()) {
        const auto drv = sink.get_driver_pin();
        if (drv.is_const()) {
          const auto& value = const_of(drv);
          if (value.has_unknowns() || !value.is_known_false()) {
            return false;
          }
        } else {
          has_data = true;
          pending.push_back({drv, false});
        }
      }
      if (!has_data) {
        return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

std::string Cgen_verilog::get_append_to_name(std::string_view name, std::string_view ext) {
  if (!name.empty() && name.front() == '\\') {
    return absl::StrCat("\\", ext, name.substr(1, name.size() - 1), " ");
  }

  return absl::StrCat(ext, name);
}

std::string Cgen_verilog::get_unique_decl_name(std::string_view name) {
  std::string base{name};
  auto [it, inserted] = declared_name_counts.insert({base, 1});
  if (inserted) {
    return base;
  }
  int n = it->second;  // copy out: a later insert() may rehash and invalidate `it`

  // Escaped Verilog id (`\name `): the `_cgen<N>` suffix goes before the
  // trailing space. Keep bumping N until the candidate is itself unused, then
  // RESERVE it — so a suffixed name can never alias a user signal, a port (the
  // io decls are pre-seeded in do_from_graph), or a previously-emitted name.
  const bool escaped = !base.empty() && base.front() == '\\';
  std::string core = base;
  if (escaped) {
    while (!core.empty() && core.back() == ' ') {
      core.pop_back();
    }
  }
  std::string result;
  do {
    result = escaped ? absl::StrCat(core, "_cgen", n++, " ") : absl::StrCat(core, "_cgen", n++);
  } while (!declared_name_counts.insert({result, 1}).second);
  declared_name_counts[base] = n;  // persist the advanced counter for the next call
  return result;
}

std::string Cgen_verilog::get_expression(const hhds::Pin_class& dpin) {
  if (auto it = pin2var.find(dpin.get_class_index()); it != pin2var.end()) {
    return it->second;
  }
  if (auto it = pin2expr.find(dpin.get_class_index()); it != pin2expr.end()) {
    return it->second.needs_parenthesis ? absl::StrCat("(", it->second.var, ")") : it->second.var;
  }
  if (dpin.is_const()) {
    return absl::StrCat("(", const_to_verilog(const_of(dpin)), ")");
  }
  const auto ready
      = [&](const hhds::Pin_class& pin) { return pin.is_const() || pin2var.contains(pin.get_class_index()) || pin2expr.contains(pin.get_class_index()); };
  const auto inlineable = [](const hhds::Pin_class& pin) { return expression_inlines(pin); };

  // The normal forward traversal has already cached producers. For a producer
  // first encountered through a consumer, build its dependency cone with an
  // explicit postorder worklist. Never recurse through the graph: a cycle or a
  // long chain must not exhaust the host stack. build_simple_expr reads only
  // constants, declared nets, or expressions cached by this worklist.
  struct Pending_expression {
    hhds::Pin_class pin;
    bool expanded;
  };
  std::vector<Pending_expression> pending{
      {dpin, false}
  };
  absl::flat_hash_set<pin_key_t> active;
  while (!pending.empty()) {
    const auto [pin, expanded] = pending.back();
    pending.pop_back();
    if (ready(pin)) {
      continue;
    }
    const auto key = pin.get_class_index();
    if (!inlineable(pin)) {
      const auto name = pin_wire_name(pin);
      pin2expr.emplace(key, Expr(name.empty() ? "'hx /*cgen-miss*/" : get_scaped_name(name), false));
      continue;
    }
    const auto node = pin.get_master_node();
    if (expanded) {
      auto expr = build_simple_expr(nullptr, node);
      pin2expr.emplace(key, Expr(expr, true));
      active.erase(key);
      continue;
    }
    if (!active.insert(key).second) {
      livehd::diag::err("inou.cgen.verilog", "expression-cycle", "unsupported")
          .msg("cannot inline cyclic expression at '{}'", pin_wire_name(pin))
          .hint("the combinational cycle requires an explicit net before Verilog emission")
          .fatal();
      return {};
    }
    pending.push_back({pin, true});
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      if (!ready(drv)) {
        pending.push_back({drv, false});
      }
    }
  }

  if (auto it = pin2var.find(dpin.get_class_index()); it != pin2var.end()) {
    return it->second;
  }
  if (auto it = pin2expr.find(dpin.get_class_index()); it != pin2expr.end()) {
    return it->second.needs_parenthesis ? absl::StrCat("(", it->second.var, ")") : it->second.var;
  }
  return absl::StrCat("(", const_to_verilog(const_of(dpin)), ")");
}

bool Cgen_verilog::declared_unsigned_net(const hhds::Pin_class& dpin) const {
  if (dpin.is_invalid() || dpin.is_const()) {
    return false;
  }
  return pin2var.contains(dpin.get_class_index()) && pin2var_unsigned_.contains(dpin.get_class_index());
}

std::string Cgen_verilog::sized_value(const hhds::Pin_class& dpin, std::string_view expr) {
  auto sized = absl::StrCat(bits_of(dpin), "'(", expr, ")");
  return operand_reads_signed(dpin) ? sized : absl::StrCat("$unsigned(", sized, ")");
}

std::string Cgen_verilog::signed_operand(const hhds::Pin_class& dpin, std::string_view expr) const {
  if (!declared_unsigned_net(dpin)) {
    if (!dpin.is_const() && !operand_reads_signed(dpin) && bits_of(dpin) > 0) {
      // An inlined unsigned expression (including a reduction/comparison)
      // also makes Verilog arithmetic unsigned. Give it its inferred width
      // before the concatenation makes it self-determined: an inlined u8+u8
      // still needs its ninth carry bit here.
      return absl::StrCat("$signed({1'b0,", bits_of(dpin), "'(", expr, ")})");
    }
    return std::string{expr};
  }
  // `{1'b0, x}` is self-determined at x's declared width + 1 (safe: x IS a
  // declared net here), and $signed of that is the same non-negative value in a
  // signed expression. `$signed(x)` alone would read 8'hff as -1.
  return absl::StrCat("$signed({1'b0,", expr, "})");
}

bool Cgen_verilog::mixes_operand_signs(const hhds::Node_class& node) const {
  bool saw_signed = false;
  bool saw_unsigned = false;
  for (const auto& sink : node.inp_sorted_pins()) {
    const auto drv = sink.get_driver_pin();
    if (operand_reads_signed(drv)) {
      saw_signed = true;
    } else if (!drv.is_const()) {
      saw_unsigned = true;
    }
  }
  return saw_signed && saw_unsigned;
}

std::string Cgen_verilog::add_expression(std::string_view txt_seq, std::string_view txt_op, const hhds::Pin_class& dpin) {
  auto expr = get_expression(dpin);

  if (txt_seq.empty()) {
    return expr;
  }

  return absl::StrCat(txt_seq, " ", txt_op, " ", expr);
}

// Record one source-map segment for the statement about to be
// emitted for `node`. The SourceId (stamped by tolg/yosys ingress) resolves
// through the Source_locator at write time; a combined id displays as its
// primary anchor (lossy by design — the full id rides x_hhds).
void Cgen_verilog::note_src(const std::shared_ptr<File_output>& fout, const hhds::Node_class& node) {
  if (!srcmap) {
    return;
  }
  auto ref = node.attr(hhds::attrs::srcid);
  if (!ref.has()) {
    return;
  }
  // prepend offset added at write time
  map_segments_.push_back({static_cast<uint32_t>(fout->append_line()), 0, ref.get()});
}

void Cgen_verilog::note_module(const std::shared_ptr<File_output>& fout) {
  if (!srcmap || module_anchor_.is_invalid()) {
    return;
  }
  note_src(fout, module_anchor_);
}

void Cgen_verilog::write_srcmap(const std::shared_ptr<File_output>& fout, const std::string& filename, const hhds::Source_locator& sl) {
  if (!srcmap || map_segments_.empty()) {
    return;
  }
  // Prepends (the `include lines) land before every appended line: shift the
  // recorded append-relative lines to their final absolute positions.
  for (auto& seg : map_segments_) {
    seg.gen_line += static_cast<uint32_t>(fout->prepend_lines());
  }
  const auto slash = filename.find_last_of('/');
  std::string basename = slash == std::string::npos ? filename : filename.substr(slash + 1);
  fout->append("//# sourceMappingURL=", basename, ".map\n");
  std::ofstream ofs(filename + ".map");
  if (ofs.is_open()) {
    ofs << hhds::sourcemap::to_json(basename, sl, std::move(map_segments_));
  }
}

void Cgen_verilog::process_flop(std::shared_ptr<File_output> fout, const hhds::Node_class& node) {
  note_src(fout, node);
  auto sink_d = find_sink_pin(node, "din");
  auto dpin_d = get_driver(sink_d);
  auto dpin_q = node.get_driver_pin(0);

  auto pin_name = get_wire_or_const(dpin_q);
  const auto name_next = get_append_to_name(pin_name, "___next_");

  if (dpin_d.is_invalid()) {
    fout->append("  ", name_next, " = 'hx; // disconnected flop\n");
  } else {
    fout->append("  ", name_next, " = ", get_expression(dpin_d), ";\n");
  }
}

// A level-sensitive latch (yosys $dlatch). Unlike a flop it has no `___next_`
// combinational half: it is emitted directly as
// `always_latch if (en) q <= d;`, which yosys re-reads as a $dlatch and our own
// slang reader classifies into latch_syms_. The reader maps EN->enable,
// D->din, and connects a const-0 `posclk` only for active-low enable
// (EN_POLARITY==false), so a known-false posclk means the transparent level is
// `!enable` (e.g. prim_clk_gate's `if (!clk_i)`).
void Cgen_verilog::process_latch(std::shared_ptr<File_output> fout, const hhds::Node_class& node) {
  auto dpin_q = node.get_driver_pin(0);
  // create_locals may have de-collided Q from a directly connected module
  // output (for example `q_cgen1`).  Write the declared storage variable,
  // then let create_outputs publish it, exactly as the flop path does.
  auto name = get_wire_or_const(dpin_q);

  auto din_dpin = get_driver(find_sink_pin(node, "din"));
  auto en_dpin = get_driver(find_sink_pin(node, "enable"));
  if (din_dpin.is_invalid()) {
    return;  // malformed latch: leave the declared reg inert rather than emit garbage
  }
  // A MISSING enable means ALWAYS TRANSPARENT, not malformed. upass.tolg only
  // wires the pin when the enable is a real condition -- "the true const =>
  // unconditionally written (no enable needed)" (see its finalize_regs). That
  // contract is fine for a Flop, but this function used to bail on the absent
  // pin and emit NOTHING, leaving the latch's Q (often a module output, since a
  // `reg` written from an `always @(*)` lands here) with no driver at all. The
  // netlist then read X and lgcheck REFUTED the round trip -- e.g. a full
  // `case` with a `default`, which is transparent on every path.
  // VALUE context: get_expression, not get_wire_or_const. A
  // computed, single-fanout din/enable driver is INLINED into pin2expr and
  // never gets a wire of its own; get_wire_or_const ignores pin2expr and would
  // emit its bare, undeclared name. iverilog rejects that outright, while yosys
  // silently invents an implicit wire (reading X) and lgcheck then REFUTES the
  // round-trip. The flop path already uses get_expression for exactly this
  // reason (see process_flop and the `initial` pin's rationale comment).
  auto din = get_expression(din_dpin);
  auto enable = en_dpin.is_invalid() ? std::string{} : get_expression(en_dpin);

  bool neg_en = false;
  auto posclk_dpin = get_driver(find_sink_pin(node, "posclk"));
  if (posclk_dpin.is_const()) {
    neg_en = const_of(posclk_dpin).is_known_false();
  }

  // A CONSTANT-TRUE enable is the always-transparent case spelled differently:
  // the direct slang -> lg path wires an explicit `1` where the Pyrope path
  // omits the pin entirely. Normalize to "no enable" so both spellings take the
  // combinational emission below. A constant-FALSE enable is left alone -- `if
  // (0)` is an honest rendering of a latch that never opens.
  if (!enable.empty() && en_dpin.is_const()) {
    if (const auto& c = const_of(en_dpin); !c.has_unknowns()) {
      if (neg_en ? c.is_known_zero() : !c.is_known_zero()) {
        enable.clear();
      }
    }
  }

  // RESET. A latch's reset is inherently ASYNCHRONOUS — there is
  // no clock edge to synchronize to — so it is emitted as the FIRST branch,
  // ahead of the transparency test:
  //     always_latch begin
  //       if (rst) q <= <initial>;
  //       else if (en) q <= d;
  //     end
  // which is the $adlatch shape. `negreset` inverts the test, `initial` gives
  // the value (default 0). Absent reset_pin => the plain two-line form below,
  // byte-identical to what M1 emitted.
  std::string rst_test;
  std::string rst_val = "'h0";
  if (auto rst_dpin = get_driver(find_sink_pin(node, "reset_pin")); !rst_dpin.is_invalid()) {
    bool negreset = false;
    if (auto np = get_driver(find_sink_pin(node, "negreset")); np.is_const()) {
      negreset = !const_of(np).is_known_false();
    }
    rst_test = absl::StrCat(negreset ? "!" : "", get_expression(rst_dpin));
    if (auto init_dpin = get_driver(find_sink_pin(node, "initial")); !init_dpin.is_invalid()) {
      rst_val = get_expression(init_dpin);
    }
  }

  note_src(fout, node);
  // `always_latch` + NONBLOCKING `<=`, not `always @*` + blocking `=`
  //. yosys re-infers a latch from either, but our own slang
  // reader classifies a non-edge `always` with BLOCKING writes as plain
  // combinational logic — so the old emission could not round-trip through our
  // front end (Verilog -> slang lost the Latch cell entirely). `always_latch`
  // also states the intent to every downstream tool instead of relying on
  // inference.
  // ALWAYS TRANSPARENT (no enable pin): the cell stores nothing — every path
  // writes it — so it is plain combinational logic and must be emitted as
  // `always_comb` with a BLOCKING write. `always_latch` would be a lie yosys
  // refuses outright ("No latch inferred for signal ... from always_latch
  // process"), which lgcheck reports as a failed miter, i.e. still no round
  // trip. This is the shape of a full `case` with a `default` inside an
  // `always @(*)`.
  if (enable.empty()) {
    fout->append("always_comb begin\n");
    if (rst_test.empty()) {
      fout->append(absl::StrCat("  ", name, " = ", din, ";\n"));
    } else {
      fout->append(absl::StrCat("  if (", rst_test, ") ", name, " = ", rst_val, ";\n"));
      fout->append(absl::StrCat("  else ", name, " = ", din, ";\n"));
    }
    fout->append("end\n");
    return;
  }
  fout->append("always_latch begin\n");
  if (rst_test.empty()) {
    fout->append(absl::StrCat("  if (", neg_en ? "!" : "", enable, ") ", name, " <= ", din, ";\n"));
  } else {
    fout->append(absl::StrCat("  if (", rst_test, ") ", name, " <= ", rst_val, ";\n"));
    fout->append(absl::StrCat("  else if (", neg_en ? "!" : "", enable, ") ", name, " <= ", din, ";\n"));
  }
  fout->append("end\n");
}

// Generate a cgen_memory_[multiclock_]<R>rd_<W>wr module mirroring the static
// tech/rtl wrapper templates, for (R,W,clock) shapes tech/rtl does not ship
// (e.g. a register file that reads out all entries -> many read ports, or a
// multi-clock RF). Semantics match the templates exactly: port-order write
// priority (the highest enabled write port wins a same-address collision, i.e.
// the LAST program write), a per-(READ,WRITE) FWD matrix (bit k*n_wr+j forwards
// write port j to read port k), the parallel UNDEF matrix (same layout; the
// collision reads x instead — Pyrope `ordering="none"`), and LATENCY_0 (==1
// flops the output once, ==0 async). Uses $clog2 instead of the `log2 macro to
// avoid depending on a macro that may not be in scope when emitted inline.
std::string Cgen_verilog::gen_mem_wrapper(const std::string& mod_name, int n_rd, const std::vector<int>& wr_clock_of, bool single_clock,
                                          bool no_collision_bypass, bool lane_bounds) {
  const int n_wr = static_cast<int>(wr_clock_of.size());
  std::string s;
  const auto guard = absl::StrCat("LIVEHD_", absl::AsciiStrToUpper(mod_name), "_DEFINED");
  s += absl::StrCat("`ifndef ", guard, "\n`define ", guard, "\nmodule ", mod_name, "\n");
  // FWD is the per-(read,write) matrix (bit k*n_wr+j) and can exceed a plain
  // integer parameter's 32 bits, so it is explicitly sized to THIS shape's
  // n_rd*n_wr (floored at 256 to match the shipped tech/rtl templates). A
  // wide register file (many read and write sites) runs the matrix past 256
  // bits, and a fixed width would silently drop the high read-port rows.
  // ... but the direct-read specialization reads NEITHER matrix, and its whole
  // reason to exist is the shape (thousands of ports) whose n_rd*n_wr product
  // runs into the millions. Declaring two multi-megabit parameters no logic
  // touches re-creates the gigabyte-Verilog problem the specialization avoids,
  // so keep them at the shipped-template floor there (every caller passes 0).
  const int fwd_w = no_collision_bypass ? 256 : std::max(256, n_rd * n_wr);
  s += absl::StrCat("  #(parameter BITS = 4, SIZE=128, parameter [", fwd_w - 1, ":0] FWD=1, parameter LATENCY_0=1, WENSIZE=1,\n");
  // Keep all existing positional parameters in order.
  s += absl::StrCat("    parameter INIT_EN=0, parameter [BITS*SIZE-1:0] INIT=0, parameter [", fwd_w - 1, ":0] UNDEF=0");
  if (lane_bounds) {
    // The same generated module can serve instances with different write
    // masks. Default to the full loop of independently enabled lanes.
    for (int j = 0; j < n_wr; ++j) {
      absl::StrAppend(&s, ",\n    parameter integer FIRST_", j, "=0, LIMIT_", j, "=WENSIZE, SPAN_", j, "=1");
    }
  }
  s += ")\n  (\n";
  bool first = true;
  auto port = [&](const std::string& decl) {
    s += (first ? "    " : "   ,") + decl + "\n";
    first = false;
  };
  if (single_clock) {
    port("input clk");
  }
  for (int k = 0; k < n_rd; ++k) {
    port(absl::StrCat("input [(SIZE > 1 ? $clog2(SIZE)-1 : 0):0] rd_addr_", k));
    port(absl::StrCat("input rd_enable_", k));
    if (!single_clock) {
      port(absl::StrCat("input rd_clock_", k));
    }
    port(absl::StrCat("output reg [BITS-1:0] rd_dout_", k));
  }
  for (int j = 0; j < n_wr; ++j) {
    port(absl::StrCat("input [(SIZE > 1 ? $clog2(SIZE)-1 : 0):0] wr_addr_", j));
    port(absl::StrCat("input [WENSIZE-1:0] wr_enable_", j));
    if (!single_clock) {
      port(absl::StrCat("input wr_clock_", j));
    }
    port(absl::StrCat("input [BITS-1:0] wr_din_", j));
  }
  s += "  );\n";
  s += "localparam MASKSIZE = BITS/WENSIZE;\n";
  s += "reg [BITS-1:0] data[SIZE-1:0];\n";
  s += "generate if (INIT_EN) begin:BLOCK_INIT\n";
  s += "  integer ii;\n  initial for(ii=0;ii<SIZE;ii=ii+1) data[ii] = INIT[ii*BITS +: BITS];\n";
  s += "end endgenerate\n";
  // WRITE: single-clock = one always with all ports (port-order priority);
  // multiclock = one always per write clock.
  s += "integer i;\n";
  auto wr_body = [&](int j) {
    const auto first_lane = lane_bounds ? absl::StrCat("FIRST_", j) : "0";
    const auto limit = lane_bounds ? absl::StrCat("LIMIT_", j) : "WENSIZE";
    const auto width = lane_bounds ? absl::StrCat("SPAN_", j, "*MASKSIZE") : "MASKSIZE";
    absl::StrAppend(&s, "  for(i=", first_lane, ";i<", limit, ";i=i+1) if(wr_enable_", j, "[i]) data[wr_addr_", j, "][i*MASKSIZE +: ", width, "] <= wr_din_", j,
                    "[i*MASKSIZE +: ", width, "];\n");
  };
  if (single_clock && n_wr > 0) {
    s += "always @(posedge clk) begin\n";
    for (int j = 0; j < n_wr; ++j) {
      wr_body(j);
    }
    s += "end\n";
  } else {
    // The ports of one clock share a block: the last write of a process wins.
    for (int j = 0; j < n_wr; ++j) {
      if (wr_clock_of[j] != j) {
        continue;
      }
      s += absl::StrCat("always @(posedge wr_clock_", j, ") begin\n");
      for (int k = j; k < n_wr; ++k) {
        if (wr_clock_of[k] == j) {
          wr_body(k);
        }
      }
      s += "end\n";
    }
  }
  // READ ports
  for (int k = 0; k < n_rd; ++k) {
    s += absl::StrCat("reg [BITS-1:0] d", k, "_mem;\n");
    s += absl::StrCat("always_comb d", k, "_mem = rd_enable_", k, " ? data[rd_addr_", k, "] : {BITS{1'bx}};\n");
    std::string read_value = absl::StrCat("d", k, "_mem");
    if (!no_collision_bypass) {
      read_value = absl::StrCat("d", k, "_fwd");
      s += absl::StrCat("reg [BITS-1:0] ", read_value, ";\n");
      s += absl::StrCat("genvar fwd_j", k, ";\n");
      s += absl::StrCat("generate for(fwd_j", k, "=0;fwd_j", k, "<WENSIZE;fwd_j", k, "=fwd_j", k, "+1) begin:FWD_BLOCK_CALC_", k, "\n");
      s += absl::StrCat("  always_comb ", read_value, "[fwd_j", k, "*MASKSIZE +: MASKSIZE] =\n");
      // FWD is a per-(read,write) matrix: bit (k*n_wr + j) forwards write port j
      // to read port k. Later write ports override earlier ones so a same-address
      // multi-write forwards the LAST writer, matching the storage priority in
      // the always block above (which is why this chain runs j high -> low).
      // UNDEF is the same matrix for "the collision is undefined": its rung goes
      // FIRST within a write port (the two bits are mutually exclusive, so the
      // order only matters if a caller sets both) but stays INSIDE the per-port
      // step, so a low port's UNDEF can never beat a high port's FWD.
      for (int j = n_wr - 1; j >= 0; --j) {
        s += absl::StrCat("    (((UNDEF >> ", k * n_wr + j, ") & 1) != 0 && wr_enable_", j, "[fwd_j", k, "] && (wr_addr_", j, " == rd_addr_", k,
                          ")) ? {MASKSIZE{1'bx}} :\n");
        s += absl::StrCat("    (((FWD >> ", k * n_wr + j, ") & 1) != 0 && wr_enable_", j, "[fwd_j", k, "] && (wr_addr_", j, " == rd_addr_", k, ")) ? wr_din_",
                          j, "[fwd_j", k, "*MASKSIZE +: MASKSIZE] :\n");
      }
      s += absl::StrCat("    d", k, "_mem[fwd_j", k, "*MASKSIZE +: MASKSIZE];\n");
      s += "end endgenerate\n";
    }
    s += absl::StrCat("generate if (LATENCY_0==1) begin:BLOCK_RD_LAT_", k, "\n");
    // HOLD when the read is disabled. yosys $mem_v2 RD_EN on a SYNC read port
    // is a clock enable on the output register -- that is what the import maps
    // it to, what pass.lean models (`sram_sync_read_reg_next ren raw cur =
    // if ren then raw else cur`), and what pass.single_edge relies on when it
    // folds a gated clock into this enable. Updating unconditionally made a
    // disabled cycle load the DISABLED read value (x, hence 0 under
    // --x-assign 0) instead of holding, which is a different function. Each
    // read port is gated by its OWN enable.
    s += absl::StrCat("  always @(posedge ", single_clock ? std::string("clk") : absl::StrCat("rd_clock_", k), ") if (rd_enable_", k, ") rd_dout_", k,
                      " <= ", read_value, ";\n");
    s += absl::StrCat("end else begin:BLOCK_RD_COMB_", k, "\n  assign rd_dout_", k, " = ", read_value, ";\nend endgenerate\n");
  }
  s += absl::StrCat("endmodule\n`endif // ", guard, "\n");
  return s;
}

void Cgen_verilog::process_memory(std::shared_ptr<File_output> fout, const hhds::Node_class& node) {
  using livehd::graph_util::Memory_access;
  using livehd::graph_util::memory_accesses;
  using livehd::graph_util::Memory_forwarding_row;
  using livehd::graph_util::memory_read_output;
  note_src(fout, node);
  // Derived net names must be composed BEFORE escaping: an escaped identifier
  // ends at its terminating space, so escape-then-append yields `\mem _data`
  // (two tokens). Memory nodes now carry their RTL name (tolg set_name), which
  // can be a Verilog keyword or a dotted bundle-field path.
  const auto iraw = std::string(default_instance_name(node));
  const auto image = livehd::graph_util::memory_image_of(node);
  auto iname = memory_instance_name(node);

  struct Port_field {
    bool rdport = false;
    hhds::Pin_class enable;
    hhds::Pin_class addr;
    hhds::Pin_class clock;
    hhds::Pin_class din;  // only for write port
  };
  std::vector<Port_field> port_vector;

  int mem_size = 0;
  int mem_bits = 0;
  hhds::Pin_class mem_fwd_dpin;    // per-(read,write) forwarding matrix (may exceed 64 bits)
  hhds::Pin_class mem_undef_dpin;  // per-(read,write) UNDEFINED-on-collision matrix (same layout)
  int mem_type = 2;                // array by default
  int mem_wensize = 0;
  bool mem_posclk = true;

  hhds::Pin_class mem_init_dpin;  // comptime contents OR (whole-array) runtime reset-value bus (entry 0 in the low bits)
  // Whole-array pins (driven => this cell is a whole-array memory: one `update`
  // bus instead of N per-entry write ports; an async `read_all` output).
  hhds::Pin_class mem_update_dpin;         // whole-array next-state bus (size*bits, entry 0 low)
  hhds::Pin_class mem_update_enable_dpin;  // optional bulk-update enable (absent => always-on)
  hhds::Pin_class mem_reset_dpin;          // 1-bit reset condition (registered whole-array)

  for (const auto& sink : node.inp_sorted_pins()) {
    const auto drv = sink.get_driver_pin();
    // HHDS does not store LiveHD's per-sink-name convention; derive the
    // name from the port_id via Ntype::get_sink_name. For memory the names
    // wrap with `pid % Memory_port_stride` (see Ntype::get_sink_name).
    auto raw_pid = static_cast<int>(sink.get_port_id());
    auto pin_name = Ntype::get_sink_name(Ntype_op::Memory, raw_pid);
    size_t port_id = static_cast<size_t>(raw_pid) / Ntype::Memory_port_stride;

    if (port_vector.size() <= port_id) {
      port_vector.resize(1 + port_id);
    }

    if (pin_name == "bits") {
      if (!drv.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant for bits not {}", debug_name(node), debug_name(drv.get_master_node()))
            .fatal();
        return;
      }
      mem_bits = const_of(drv).to_just_i64();
    } else if (pin_name == "size") {
      if (!drv.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant for size not {}", debug_name(node), debug_name(drv.get_master_node()))
            .fatal();
        return;
      }
      mem_size = const_of(drv).to_just_i64();
    } else if (pin_name == "type") {
      if (!drv.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant type not {}", debug_name(node), debug_name(drv.get_master_node()))
            .fatal();
        return;
      }
      mem_type = const_of(drv).to_just_i64();
    } else if (pin_name == "posclk") {
      if (!drv.is_const() || !const_of(drv).is_just_i64() || const_of(drv).to_just_i64() == Ntype::Memory_posclk_mixed) {
        livehd::diag::err("inou.cgen", "mem-clock-edge", "unsupported")
            .msg("memory {} requires per-port clock edge polarity, which Verilog emission does not support", debug_name(node))
            .fatal();
        return;
      }
      mem_posclk = !const_of(drv).is_known_zero();
    } else if (pin_name == "wensize") {
      if (!drv.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant for wensize not {}", debug_name(node), debug_name(drv.get_master_node()))
            .fatal();
        return;
      }
      mem_wensize = const_of(drv).to_just_i64();
    } else if (pin_name == "fwd") {
      if (!drv.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant for fwd not {}", debug_name(node), debug_name(drv.get_master_node()))
            .fatal();
        return;
      }
      mem_fwd_dpin = drv;
    } else if (pin_name == "undef") {
      if (!drv.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant for undef not {}", debug_name(node), debug_name(drv.get_master_node()))
            .fatal();
        return;
      }
      mem_undef_dpin = drv;
    } else if (pin_name == "initial") {
      // For a plain memory `initial` is the comptime power-on contents; for a
      // whole-array cell (the `update` pin is driven) it is the RUNTIME reset
      // value bus, so do not force a constant here — the const-consuming paths
      // (wrapper INIT param, type-2 default fill) only run when there is no update.
      mem_init_dpin = drv;
    } else if (pin_name == "update") {
      mem_update_dpin = drv;
    } else if (pin_name == "update_enable") {  // MUST precede the ends_with("enable") per-port branch below
      mem_update_enable_dpin = drv;
    } else if (pin_name == "reset") {
      mem_reset_dpin = drv;
    } else if (str_tools::ends_with(pin_name, "clock_pin")) {
      port_vector[port_id].clock = drv;
    } else if (str_tools::ends_with(pin_name, "addr")) {
      port_vector[port_id].addr = drv;
    } else if (str_tools::ends_with(pin_name, "enable")) {
      port_vector[port_id].enable = drv;
    } else if (str_tools::ends_with(pin_name, "din")) {
      port_vector[port_id].din = drv;
    } else if (str_tools::ends_with(pin_name, "rdport")) {
      if (!drv.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant rdport not {}", debug_name(node), debug_name(drv.get_master_node()))
            .fatal();
        return;
      }
      const auto& v = const_of(drv);
      bool rdport = !v.is_known_false();
      port_vector[port_id].rdport = rdport;
    }
  }
  const auto accesses = memory_accesses(port_vector, [](const auto& p) {
    return p.addr.is_invalid() && p.din.is_invalid() && p.enable.is_invalid() ? Memory_access::absent : p.rdport ? Memory_access::read : Memory_access::write;
  });
  const auto n_rd_ports = static_cast<int>(accesses.reads.size());
  const auto n_wr_ports = static_cast<int>(accesses.writes.size());

  int mem_addr_bits = 1;
  for (uint64_t n = mem_size > 1 ? static_cast<uint64_t>(mem_size - 1) : 0; n > 1; n >>= 1) {
    ++mem_addr_bits;
  }

  // Which DRIVER pids does anything actually read? A read port nothing consumes
  // has no dout pin at all, and `get_driver_pin` is not a safe probe for that:
  // hhds `Graph::find_pin` ASSERTS on a port that was never created (only an
  // NDEBUG build silently hands back an invalid pin). Ask the out edges, which
  // is also the exact question -- "is there a net to drive?".
  absl::flat_hash_set<uint32_t> live_dout_pids;
  for (const auto& odrv : node.out_sorted_pins()) {
    live_dout_pids.insert(static_cast<uint32_t>(odrv.get_port_id()));
  }
  // Does anything read the WHOLE array (the reserved read_all driver pid)?
  // Computed here because it selects the emission style below, not just what
  // that style emits.
  const bool wants_read_all = live_dout_pids.contains(static_cast<uint32_t>(Ntype::Memory_readall_pid));
  bool needs_forwarding_chain = mem_type == Ntype::Memory_type_array && mem_wensize > 1;
  if (mem_type == Ntype::Memory_type_array && !mem_fwd_dpin.is_invalid()) {
    int previous = 0;
    for (int r = 0; r < n_rd_ports; ++r) {
      const auto row = Memory_forwarding_row(const_of(mem_fwd_dpin), n_wr_ports, r).prefix();
      if (!row || *row < previous) {
        needs_forwarding_chain = true;
        break;
      }
      previous = *row;
    }
  }

  // Bits [lo, lo+w) of a port value, extended by its own sign past its width,
  // as the port connection of a wrapper does. A narrower-than-entry net must
  // not be part-selected past its top (and a scalar not at all), and a
  // constant is spelled as its own lane literal: a part select of a literal
  // is not Verilog.
  const auto lane_text = [&](const hhds::Pin_class& pin, int lo, int w) -> std::string {
    if (pin.is_const()) {
      const auto& v = const_of(pin);
      std::string b;
      for (int i = lo + w - 1; i >= lo; --i) {
        b += v.unknown_bit_test(i) ? 'x' : (v.bit_test(i) ? '1' : '0');
      }
      return absl::StrCat(w, "'b", b);
    }
    const auto txt = get_wire_or_const(pin, mem_bits, true);
    const int nb = bits_of(pin);
    const int hi = lo + w - 1;
    const auto top = is_unsign(pin) ? std::string{"1'b0"} : nb == 1 ? txt : absl::StrCat(txt, "[", nb - 1, "]");
    if (nb > 0 && lo >= nb) {  // entirely above the value
      return is_unsign(pin) ? absl::StrCat(w, "'b0") : absl::StrCat("{", w, "{", top, "}}");
    }
    if (nb == 1) {
      return w == 1 ? txt : absl::StrCat("{{", w - 1, "{", top, "}},", txt, "}");
    }
    if (nb > 0 && hi >= nb) {  // straddles the value's top
      return absl::StrCat("{{", hi - nb + 1, "{", top, "}},", txt, "[", nb - 1, ":", lo, "]}");
    }
    return w == 1 ? absl::StrCat(txt, "[", lo, "]") : absl::StrCat(txt, "[", hi, ":", lo, "]");
  };
  // A port value read at `width` bits. Structural emission declares every net
  // unsigned, so a narrower signed one has its sign spelled.
  const auto port_text = [&](const hhds::Pin_class& pin, int width) {
    const bool fill = structural_wiring_ && !pin.is_const() && !is_unsign(pin) && bits_of(pin) > 0 && bits_of(pin) < width;
    return fill ? lane_text(pin, 0, width) : get_wire_or_const(pin, width, true);
  };

  // ── Inline reg-array memory ────────────────────────────────────────────────
  // Taken when the `update` bus is driven (the entire array is (re)written from
  // one bus instead of N per-entry write ports: registered when a clock is
  // present, else combinational; per-port writes still apply and OVERRIDE the
  // bulk update, emitted after it so last-write wins) -- OR when anything reads
  // the array WHOLE.
  //
  // read_all is the second trigger because the cgen_memory_* wrappers below
  // expose only their per-port douts: they have no whole-array output and no
  // way to add one, so a memory with a read_all used to emit its `_dout_1048576`
  // wire and then leave it UNDRIVEN -- valid-looking Verilog whose whole-array
  // reader silently reads nothing (measured on a packed reg array that is both
  // element-indexed and assigned whole; it LEC-refuted). The wrappers also
  // cannot carry a runtime reset bus or an update bus, which is the original
  // reason this path exists -- and the third trigger: a whole-array `reset`
  // (every `reg m:[N]T = <const>` with a reset, upass.tolg finalize_mems) has
  // no wrapper port either.
  //
  // Same-cycle collisions: a registered per-port read below is a continuous
  // read off the array reg (the COMMITTED value) topped by an explicit
  // forwarding chain built from the cell's FWD/UNDEF matrices -- the same
  // per-(read,write) semantics the cgen_memory_* wrappers implement -- so an
  // `ordering="program"`/`"fwd"`/`"none"` memory diverted here keeps its
  // graph-level meaning. (A whole-array `update` cell never gets a real
  // matrix: tolg leaves `fwd` at its provisional declare value there, and a
  // clocked bulk update is a next-state no same-cycle read observes, so that
  // cell reads the committed contents only.)
  if (image && (!mem_update_dpin.is_invalid() || wants_read_all || !mem_reset_dpin.is_invalid())) {
    livehd::diag::err("inou.cgen", "readmem-bulk", "unsupported")
        .msg("externally initialized memory requires element read/write ports; bulk update/reset is unsupported")
        .fatal();
    return;
  }
  if (!mem_update_dpin.is_invalid() || wants_read_all || !mem_reset_dpin.is_invalid() || needs_forwarding_chain) {
    const bool has_update = !mem_update_dpin.is_invalid();
    const int lanes = mem_wensize > 1 ? static_cast<int>(mem_wensize) : 1;  // write-enable lanes per entry
    const int lane_w = mem_bits / lanes;
    // Inline storage uses the same reversible base name as a wrapper instance,
    // so an emit/read round trip can recover the original Memory identity.
    const auto aname = absl::StrCat(iname, "_data");
    // The FIRST clock any port carries, not port zero's. tolg always wires the
    // cell clock into port 0's block, but a graph from another front end (or a
    // reloaded `lg:`) may put it on a later port -- and now that `read_all`
    // alone diverts a cell here, guessing "no clock" would emit a clocked
    // memory as a pure `always_comb` array, silently dropping all of its state.
    // A write port's comes before a read port's.
    hhds::Pin_class clock_dpin;
    for (const bool reads : {false, true}) {
      for (const auto& p : port_vector) {
        if (clock_dpin.is_invalid() && p.rdport == reads) {
          clock_dpin = p.clock;
        }
      }
    }
    const bool registered = !clock_dpin.is_invalid();
    const int busw = mem_size * mem_bits;
    const auto invalid_const_addr = [&](const hhds::Pin_class& addr) {
      if (!addr.is_const()) {
        return false;
      }
      const auto& value = const_of(addr);
      return value.has_unknowns() || value.is_negative() || !value.is_just_i64() || value.to_just_i64() >= mem_size;
    };
    const auto unknown_entry = [&]() { return absl::StrCat(mem_bits, "'b", std::string(static_cast<size_t>(mem_bits), 'x')); };
    fout->append(absl::StrCat("reg [", mem_size - 1, ":0][", mem_bits - 1, ":0] ", aname, ";\n"));
    // Bind the buses to nets so whole-array and per-entry uses share the exact
    // same packed bit order (entry 0 in the low bits).
    const auto updbus = absl::StrCat(aname, "_upd");
    if (has_update) {
      fout->append(absl::StrCat("wire [", busw - 1, ":0] ", updbus, " = ", port_text(mem_update_dpin, busw), ";\n"));
    }
    // COMPTIME power-on contents: a constant `init` with NO runtime `reset`
    // condition (with one, the same pin is the reset-value BUS instead — see
    // below). The cgen_memory_* wrappers spell this as their INIT_EN/INIT
    // parameters; inline it is either an `initial` block (registered) or the
    // per-cycle default of the combinational always_comb. Sliced once here
    // because both consumers want the same per-entry constants.
    std::vector<std::string> init_entries;
    if (!mem_init_dpin.is_invalid() && mem_init_dpin.is_const()) {
      const auto& init_value = const_of(mem_init_dpin);
      init_entries.reserve(static_cast<size_t>(mem_size));
      for (int i = 0; i < mem_size; ++i) {
        const auto lane = init_value.get_mask_op_opt(i * mem_bits, (i + 1) * mem_bits);
        init_entries.emplace_back(const_to_verilog(*lane, mem_bits, true));
      }
    }
    std::string initbus;
    if (!mem_init_dpin.is_invalid() && !mem_reset_dpin.is_invalid()) {
      // Reset-value bus: a runtime wire on a whole-array cell, or the constant
      // reset value of `reg m:[N]T = <const>`. A constant one is ALSO the
      // power-on contents (the `initial` block below): the declaration's value
      // is both, exactly like a scalar reg's.
      initbus = absl::StrCat(aname, "_rst");
      fout->append(absl::StrCat("wire [", busw - 1, ":0] ", initbus, " = ", port_text(mem_init_dpin, busw), ";\n"));
    }
    if (registered && !init_entries.empty()) {
      // Without this a memory diverted here by read_all would silently lose its
      // power-on state. ONLY for the registered form: the combinational form
      // drives the array from an always_comb, and IEEE 1800 forbids a variable
      // written by always_comb being written by any other process — the array
      // takes its power-on contents as that block's per-cycle default instead.
      fout->append("initial begin\n");
      for (int i = 0; i < mem_size; ++i) {
        fout->append(absl::StrCat("  ", aname, "[", i, "] = ", init_entries[i], ";\n"));
      }
      fout->append("end\n");
    }
    if (registered) {
      // The clocks of the write ports, the cell's first. A port without one uses that.
      std::vector<hhds::Pin_class> clocks{clock_dpin};
      const auto clock_of = [&](const Port_field& p) { return p.clock.is_invalid() ? clock_dpin : p.clock; };
      for (const auto write : accesses.writes) {
        if (const auto clock = clock_of(port_vector[write]); std::ranges::find(clocks, clock) == clocks.end()) {
          clocks.push_back(clock);
        }
      }
      if (clocks.size() > 1 && (has_update || !mem_reset_dpin.is_invalid())) {
        livehd::diag::err("inou.cgen", "mem-multiclock-bulk", "unsupported")
            .msg("memory {} is written on several clocks and is also reset or updated as a whole", debug_name(node))
            .hint("reset the entries in the process of the clock that writes them")
            .fatal();
        return;
      }
      std::string reset_event;
      if (!mem_reset_dpin.is_invalid()) {
        if (auto a = node.attr(livehd::attrs::memory_async_reset); a.has() && a.get() != 0) {
          reset_event = absl::StrCat(" or posedge ", get_wire_or_const(mem_reset_dpin, 1, true));
        }
      }
      fout->append(absl::StrCat("always @(", mem_posclk ? "posedge " : "negedge ", get_wire_or_const(clock_dpin, 1, true), reset_event, ") begin\n"));
      std::string ind = "  ";
      if (!mem_reset_dpin.is_invalid()) {  // reset to the init/reset bus (highest priority)
        fout->append(absl::StrCat("  if (", get_wire_or_const(mem_reset_dpin, 1, true), ") begin\n"));
        if (!init_entries.empty() && !has_update) {
          // A per-port memory's CONSTANT reset value is written entry by entry,
          // the shape a hand-written reset block has (`mem[0] <= 8'd1; mem[1]
          // <= 8'd2;`). The packed `data <= 32'h04030201` form reads back
          // through slang as a whole-array store of a scalar, which Pyrope
          // BROADCASTS to every entry -- a silent per-entry corruption on any
          // non-uniform value. A whole-array `update` cell keeps the packed
          // assignment: that is the shape the reader recognizes as a bulk
          // update with a reset (per-lane writes would re-read as independent
          // write ports and lose the bulk-update identity).
          for (int i = 0; i < mem_size; ++i) {
            fout->append(absl::StrCat("    ", aname, "[", i, "] <= ", init_entries[i], ";\n"));
          }
        } else {
          fout->append(absl::StrCat("    ", aname, " <= ", initbus.empty() ? std::string("'b0") : initbus, ";\n"));
        }
        fout->append("  end else begin\n");
        ind = "    ";
      }
      const bool gated = has_update && !mem_update_enable_dpin.is_invalid();
      if (gated) {
        fout->append(absl::StrCat(ind, "if (", get_wire_or_const(mem_update_enable_dpin, 1, true), ") begin\n"));
      }
      if (has_update) {
        // Preserve the update as one packed-array assignment. The per-port
        // nonblocking writes below occur later and therefore still override it.
        fout->append(absl::StrCat(ind, gated ? "  " : "", aname, " <= ", updbus, ";\n"));
      }
      if (gated) {
        fout->append(absl::StrCat(ind, "end\n"));
      }
      const auto emit_writes = [&](const hhds::Pin_class& clock) {
        for (auto& p : port_vector) {  // per-port writes OVERRIDE the bulk update (later <= wins)
          // An unknown or out-of-range array write selects no element.
          // Emitting the literal selector makes slang reject otherwise valid
          // generated Verilog during a round trip (for example `a[3'b???]`).
          if (p.rdport || p.addr.is_invalid() || p.din.is_invalid() || invalid_const_addr(p.addr) || clock_of(p) != clock) {
            continue;
          }
          const auto addr_txt = get_wire_or_const(p.addr, mem_addr_bits, true);
          if (lanes > 1 && !p.enable.is_invalid()) {
            // wensize > 1: the enable is a per-lane mask (bit l writes lane l),
            // exactly the wrapper's `for(i<WENSIZE) if(wr_enable[i]) data[addr][i*MASKSIZE +: MASKSIZE] <= ...`.
            //
            // The enable pin may arrive NARROWER than `lanes` (upass.tolg
            // replicates a path condition across the lanes with a
            // `Mult(cond, 2^wensize-1)`, and that replication can be folded away).
            // An under-width value is extended by its sign into the port -- the
            // same reading the wrapper path below gets for free by passing the net
            // to a WENSIZE-wide port -- so a lane at or above the width of an
            // unsigned one does not write. Indexing past the width is also not
            // legal Verilog on a SCALAR net: slang refuses the whole module with
            // "scalar type cannot be indexed" (lane_text).
            const int en_bits = p.enable.is_const() ? lanes : bits_of(p.enable);
            // A constant enable is resolved here: indexing a literal is not Verilog.
            const auto lane_en = [&](int l) {
              if (p.enable.is_const()) {
                return std::string{"1'b1"};
              }
              return lane_text(p.enable, l, 1);
            };
            const auto lane_din = [&](int l) -> std::string { return lane_text(p.din, l * lane_w, lane_w); };
            for (int l = 0; l < lanes; ++l) {
              if (en_bits > 0 && l >= en_bits && is_unsign(p.enable)) {
                continue;  // this lane's enable bit is a zero-extension zero
              }
              if (p.enable.is_const() && !const_of(p.enable).bit_test(l)) {
                continue;  // a constant-zero lane never writes
              }
              const int hi = (l + 1) * lane_w - 1;
              const int lo = l * lane_w;
              fout->append(absl::StrCat(ind, "if (", lane_en(l), ") ", aname, "[", addr_txt, "][", hi, ":", lo, "] <= ", lane_din(l), ";\n"));
            }
            continue;
          }
          auto w = absl::StrCat(aname, "[", addr_txt, "] <= ", port_text(p.din, mem_bits), ";\n");
          fout->append(p.enable.is_invalid() ? absl::StrCat(ind, w) : absl::StrCat(ind, "if (", get_wire_or_const(p.enable, 1, true), ") ", w));
        }
      };
      emit_writes(clock_dpin);
      if (!mem_reset_dpin.is_invalid()) {
        fout->append("  end\n");
      }
      fout->append("end\n");
      ind = "  ";
      for (size_t i = 1; i < clocks.size(); ++i) {
        fout->append(absl::StrCat("always @(", mem_posclk ? "posedge " : "negedge ", get_wire_or_const(clocks[i], 1, true), ") begin\n"));
        emit_writes(clocks[i]);
        fout->append("end\n");
      }
    } else {  // combinational whole-array (no clock); update_enable n/a (no hold state)
      fout->append("always_comb begin\n");
      if (has_update) {
        fout->append(absl::StrCat("  ", aname, " = ", updbus, ";\n"));
      } else {
        // A combinational array holds NO state, so every entry has to be
        // assigned on every evaluation or the always_comb infers a latch and
        // stale entries survive. Default = the comptime power-on contents (zero
        // when there are none); the per-port writes below override it — the
        // same forwarding semantics the non-inline `type==2` array path emits.
        // Reachable since read_all (not just `update`) diverts a cell here.
        for (int i = 0; i < mem_size; ++i) {
          fout->append(absl::StrCat("  ", aname, "[", i, "] = ", init_entries.empty() ? absl::StrCat(mem_bits, "'b0") : init_entries[i], ";\n"));
        }
      }
      for (const auto write : accesses.writes) {
        const auto& p = port_vector[write];
        if (p.addr.is_invalid() || p.din.is_invalid() || invalid_const_addr(p.addr)) {
          continue;
        }
        const auto address = get_wire_or_const(p.addr, mem_addr_bits, true);
        if (lanes > 1) {
          for (int lane = 0; lane < lanes; ++lane) {
            const auto en = p.enable.is_invalid() ? "1'b1" : lane_text(p.enable, lane, 1);
            fout->append(absl::StrCat("  if (", en, ") ", aname, "[", address, "][", (lane + 1) * lane_w - 1, ":", lane * lane_w,
                                      "] = ", lane_text(p.din, lane * lane_w, lane_w), ";\n"));
          }
          continue;
        }
        auto w = absl::StrCat(aname, "[", address, "] = ", port_text(p.din, mem_bits), ";\n");
        fout->append(p.enable.is_invalid() ? absl::StrCat("  ", w) : absl::StrCat("  if (", get_wire_or_const(p.enable, 1, true), ") ", w));
      }
      fout->append("end\n");
    }

    // A clockless array resolves in program order: read r sees the write
    // ports its `fwd` row selects (a prefix) over the cycle's BASE contents
    // (the `update` bus, else the power-on contents). A read whose row is not
    // every write reads the base array topped by its forwarding chain; a full
    // row reads the post-write array.
    bool comb_partial = false;
    if (!registered && mem_type == 2) {
      for (int r = 0; r < n_rd_ports; ++r) {
        for (int w = 0; w < n_wr_ports; ++w) {
          const auto& wp = port_vector[accesses.writes[static_cast<size_t>(w)]];
          if (wp.addr.is_invalid() || wp.din.is_invalid()) {
            continue;
          }
          if (!mem_fwd_dpin.is_invalid() && !Memory_forwarding_row(const_of(mem_fwd_dpin), n_wr_ports, r).selects(w)) {
            comb_partial = true;
          }
        }
      }
    }
    const auto basename = absl::StrCat(aname, "_base");
    if (comb_partial) {
      fout->append(absl::StrCat("reg [", mem_size - 1, ":0][", mem_bits - 1, ":0] ", basename, ";\n"));
      fout->append("always_comb begin\n");
      if (has_update) {
        fout->append(absl::StrCat("  ", basename, " = ", updbus, ";\n"));
      } else {
        for (int i = 0; i < mem_size; ++i) {
          fout->append(absl::StrCat("  ", basename, "[", i, "] = ", init_entries.empty() ? absl::StrCat(mem_bits, "'b0") : init_entries[i], ";\n"));
        }
      }
      fout->append("end\n");
    }

    // Async reads: per-entry douts (read port N => pid n_wr_ports+N) + read_all.
    // Match create_locals: type 2 douts are variables, type 0/1 douts are
    // nets. A clockless ROM can still have type 0, so clock presence does
    // not determine whether a procedural assignment is legal.
    const bool reads_in_comb = mem_type == 2;
    if (reads_in_comb) {
      fout->append("always_comb begin\n");
    }
    auto drive = [&](const std::string& dest, const std::string& rhs) {
      fout->append(reads_in_comb ? absl::StrCat("  ", dest, " = ", rhs, ";\n") : absl::StrCat("assign ", dest, " = ", rhs, ";\n"));
    };
    int n_rd_pos = 0;
    for (auto& p : port_vector) {
      if (!p.rdport) {
        continue;
      }
      if (p.addr.is_invalid()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal").msg("array {} read port is not correctly configured", debug_name(node)).fatal();
      }
      // A read port nothing consumes simply has no dout pin, and nothing to
      // drive. NOT create_driver_pin, which is find-or-CREATE: a writer
      // quietly growing the caller's graph to name a net no one reads.
      const auto dout_pid = memory_read_output(n_wr_ports, n_rd_pos);
      ++n_rd_pos;
      if (!live_dout_pids.contains(dout_pid)) {
        continue;
      }
      auto dout_dpin = node.get_driver_pin(static_cast<hhds::Port_id>(dout_pid));
      // IEEE array semantics make a read through an unknown/out-of-range
      // index unknown. Spell that result directly: a constant unknown
      // selector is diagnosed as an invalid element by slang before lowering.
      const auto raddr = get_wire_or_const(p.addr, mem_addr_bits, true);
      std::string rhs = invalid_const_addr(p.addr) ? unknown_entry() : absl::StrCat(comb_partial ? basename : aname, "[", raddr, "]");
      if ((registered && !has_update) || comb_partial) {
        // Same-cycle forwarding chain from the cell's per-(read,write) FWD /
        // UNDEF matrices (bit r*n_wr + w, graph/cell.cpp): a later write port
        // overrides an earlier one (last writer wins, matching the nonblocking
        // storage priority above). Each rung wraps the chain built so far, so
        // it is built w low -> high: the last write port is the outermost
        // (first tested) rung and the committed read the innermost. An UNDEF
        // rung reads x. (A whole-array `update` cell keeps its provisional
        // matrix and reads the committed contents only -- see the routing
        // comment above.)
        const int r = n_rd_pos - 1;
        std::vector<std::string> lane_rhs;  // per-lane chains (wensize > 1), lane 0 first
        for (int w = 0; w < n_wr_ports; ++w) {
          const auto* it = &port_vector[accesses.writes[static_cast<size_t>(w)]];
          const bool fwd = !mem_fwd_dpin.is_invalid() && Memory_forwarding_row(const_of(mem_fwd_dpin), n_wr_ports, r).selects(w);
          const bool udf = !mem_undef_dpin.is_invalid() && Memory_forwarding_row(const_of(mem_undef_dpin), n_wr_ports, r).selects(w);
          if ((!fwd && !udf) || it->addr.is_invalid() || it->din.is_invalid() || invalid_const_addr(it->addr)) {
            continue;
          }
          if (lanes > 1) {
            // Per-lane write enables (wensize > 1): each lane keeps its own
            // chain, like the wrapper's FWD_BLOCK_CALC lanes -- a write port
            // forwards only the lanes its enable bit selects.
            if (lane_rhs.empty()) {
              for (int l = 0; l < lanes; ++l) {
                lane_rhs.push_back(invalid_const_addr(p.addr)
                                       ? absl::StrCat(lane_w, "'b", std::string(static_cast<size_t>(lane_w), 'x'))
                                       : absl::StrCat(comb_partial ? basename : aname, "[", raddr, "][", (l + 1) * lane_w - 1, ":", l * lane_w, "]"));
              }
            }
            const auto addr_hit = absl::StrCat("(", get_wire_or_const(it->addr, mem_addr_bits, true), " == ", raddr, ")");
            for (int l = 0; l < lanes; ++l) {
              std::string hit = addr_hit;
              if (!it->enable.is_invalid()) {
                if (it->enable.is_const() ? !const_of(it->enable).bit_test(l)
                                          : (is_unsign(it->enable) && bits_of(it->enable) > 0 && l >= bits_of(it->enable))) {
                  continue;  // this lane's enable bit is (or zero-extends to) zero
                }
                if (!it->enable.is_const()) {
                  hit = absl::StrCat("(", lane_text(it->enable, l, 1), " && ", addr_hit, ")");
                }
              }
              const auto val = udf ? absl::StrCat(lane_w, "'b", std::string(static_cast<size_t>(lane_w), 'x')) : lane_text(it->din, l * lane_w, lane_w);
              lane_rhs[static_cast<size_t>(l)] = absl::StrCat(hit, " ? ", val, " : ", lane_rhs[static_cast<size_t>(l)]);
            }
            continue;
          }
          std::string hit = absl::StrCat("(", get_wire_or_const(it->addr, mem_addr_bits, true), " == ", raddr, ")");
          if (!it->enable.is_invalid()) {
            hit = absl::StrCat("(", get_wire_or_const(it->enable, 1, true), " && ", hit, ")");
          }
          // The other arm is unsigned, and one unsigned arm makes Verilog
          // zero-extend both: a narrow signed value needs its sign spelled.
          const bool sign_fill = !it->din.is_const() && !is_unsign(it->din) && bits_of(it->din) > 0 && bits_of(it->din) < mem_bits;
          const auto din = sign_fill ? lane_text(it->din, 0, mem_bits) : get_wire_or_const(it->din, mem_bits, true);
          rhs = absl::StrCat(hit, " ? ", udf ? unknown_entry() : din, " : ", rhs);
        }
        if (!lane_rhs.empty()) {
          rhs = "{";
          for (int l = lanes - 1; l >= 0; --l) {
            absl::StrAppend(&rhs, "(", lane_rhs[static_cast<size_t>(l)], ")", l == 0 ? "}" : ", ");
          }
        }
      }
      drive(get_wire_or_const(dout_dpin), rhs);
    }
    if (wants_read_all) {  // packed data is already {data[size-1], ..., data[0]}
      auto ra = node.get_driver_pin(static_cast<hhds::Port_id>(Ntype::Memory_readall_pid));
      drive(get_wire_or_const(ra), aname);
    }
    if (reads_in_comb) {
      fout->append("end\n");
    }
    return;
  }

  // FAIL CLOSED on a mixed-timing memory. The guard below admits only the
  // scalar types, so Memory_type_mixed would fall through to the ARRAY path --
  // which is exactly how a memory with some asynchronous and some synchronous
  // read ports comes out as a stateless combinational lookup, with the
  // synchronous read registers gone and the write folded into an always_comb.
  // Silently emitting the wrong model is worse than refusing.
  //
  // The reader can now REPRESENT this shape (the mixed sentinel plus per-port
  // `rdport` timing), where it used to reject it at import. That is what makes
  // this check load-bearing rather than theoretical.
  if (mem_type == Ntype::Memory_type_mixed) {
    livehd::diag::err("inou.cgen", "memory-mixed-read-timing", "unsupported")
        .msg(
            "memory {} has read ports of DIFFERENT timing (some asynchronous, some synchronous); this "
            "emitter selects its memory model from the cell-global `type` and would emit a combinational "
            "array, dropping the synchronous read registers",
            debug_name(node))
        .hint(
            "per-port timing is on each read port's `rdport` pin (Ntype::Memory_rdport_async / _sync); "
            "this emitter does not read it yet")
        .fatal();
    return;
  }

  if (mem_type == 0 || mem_type == 1) {  // sync or async memory
    // Wrapper modules trigger on posedge; invert a uniform negedge clock at
    // their boundary instead of changing the memory's storage semantics.
    auto clock_expr = [&](const hhds::Pin_class& pin) {
      auto expr = get_wire_or_const(pin, 1, true);
      return mem_posclk ? expr : absl::StrCat("~(", expr, ")");
    };
    // The base clock is the FIRST clock any port carries, not port zero's (the
    // same rule as the inline path above). A port with no clock of its own
    // commits on that shared clock -- the one-clock-per-array reading pass/lec
    // and inou.cgen.sim use too. tolg leaves a store with no process clock
    // (the slang reader's `assign rf_q[0] = '0` next to an `always_ff` writing
    // the other entries -- minion's prim_rf_2r1w_preview) clockless, and it
    // can be port 0 while later ports carry the array's clock.
    bool single_clock = true;
    hhds::Pin_class base_clock_dpin;
    for (const auto& p : port_vector) {
      if (p.rdport && mem_type == 0 && !p.clock.is_invalid() && p.clock.is_const()) {
        continue;  // Yosys marks an unused asynchronous read clock with X
      }
      if (!p.clock.is_invalid()) {
        base_clock_dpin = p.clock;
        break;
      }
    }
    for (auto& p : port_vector) {
      auto& dpin = p.clock;
      if (p.rdport && mem_type == 0 && !dpin.is_invalid() && dpin.is_const()) {
        dpin = base_clock_dpin;
        continue;
      }
      if (dpin.is_invalid()) {
        dpin = base_clock_dpin;
        continue;
      }
      if (dpin != base_clock_dpin) {
        single_clock = false;
      }
    }

    if (base_clock_dpin.is_invalid() && (mem_type != 0 || n_wr_ports != 0)) {
      livehd::diag::err("inou.cgen", "mem-malformed", "internal").msg("memory {} should have a clock pin", debug_name(node)).fatal();
      return;
    }

    // A read-less memory keeps a dummy read port for the wrapper interface.
    // A ROM needs a true zero-write-port wrapper: a dummy write process would
    // introduce a state clock even when the ROM only has asynchronous reads.
    const int eff_rd = n_rd_ports > 0 ? n_rd_ports : 1;
    const int eff_wr = n_wr_ports;

    // tech/rtl carries a fixed wrapper family; anything beyond it (e.g. a
    // many-ported register file) needs a new cgen_memory_<R>rd_<W>wr.v
    // variant.
    const bool have_wrapper = single_clock ? ((eff_rd >= 1 && eff_rd <= 4 && eff_wr >= 1 && eff_wr <= 2) || (eff_rd == 1 && (eff_wr == 3 || eff_wr == 4)))
                                           : (eff_rd == 1 && eff_wr == 1);
    const bool no_collision_bypass
        = (mem_fwd_dpin.is_invalid() || const_of(mem_fwd_dpin).is_known_zero()) && (mem_undef_dpin.is_invalid() || const_of(mem_undef_dpin).is_known_zero());

    std::string name;
    name = absl::StrCat(name, "cgen_memory_", single_clock ? "" : "multiclock_");
    name = absl::StrCat(name, eff_rd, "rd_");
    name = absl::StrCat(name, eff_wr, "wr");
    // A large restored array can have thousands of read and write ports. When
    // both collision matrices are known zero (`ordering="old"`), emitting the
    // generic O(reads*writes) forwarding ladder is dead code and can grow into
    // gigabytes of Verilog. Give the direct-read specialization its own module
    // name so it can coexist with a forwarding instance of the same shape.
    // An image (`_external`) wrapper is ALWAYS generated inline, so it needs
    // the suffix even when the shape has a shipped wrapper: else an `old` and a
    // `program` image memory of one shape share a body built for whichever
    // was emitted first.
    const bool inline_body = image || !have_wrapper;
    if (image) {
      name += "_external";
    }
    if (inline_body && no_collision_bypass) {
      name += "_nofwd";
    }
    std::string lane_parameters;
    // Avoid elaborating one write per port per lane for mixed masks. A repeated
    // one-bit enable writes the whole word at once. For a sparse mask,
    // leave only the interval that can be active. The original enable
    // still gates each write and port order still decides collisions.
    if (inline_body && !image && no_collision_bypass && mem_wensize > 1 && mem_bits > 0 && mem_bits % mem_wensize == 0) {
      for (int w = 0; w < n_wr_ports; ++w) {
        const auto& en = port_vector[accesses.writes[static_cast<size_t>(w)]].enable;
        if (en.is_invalid() || en.is_const() || is_graph_input_pin(en)) {
          continue;
        }
        const auto source = en.get_master_node();
        if (type_op_of(source) == Ntype_op::Concat && bits_of(en) == mem_wensize) {
          const auto lanes = livehd::graph_util::concat_lanes(source);
          if (std::ssize(lanes) == mem_wensize
              && std::ranges::all_of(lanes, [&](const auto& lane) { return lane.width == 1 && lane.value == lanes.front().value; })) {
            absl::StrAppend(&lane_parameters, " ,.LIMIT_", w, "(1) ,.SPAN_", w, "(", mem_wensize, ")");
          }
        } else if (type_op_of(source) == Ntype_op::And && (bits_of(en) >= mem_wensize || is_unsign(en))) {
          const auto zeros = livehd::synth::bit_facts::known_zero_bits(en, mem_wensize);
          int first = 0, limit = mem_wensize;
          while (first < limit && zeros[static_cast<size_t>(first)]) {
            ++first;
          }
          while (limit > first && zeros[static_cast<size_t>(limit - 1)]) {
            --limit;
          }
          if (first > 0 || limit < mem_wensize) {
            absl::StrAppend(&lane_parameters, " ,.FIRST_", w, "(", first, ") ,.LIMIT_", w, "(", limit, ")");
          }
        }
      }
    }
    if (!lane_parameters.empty()) {
      name += "_lanes";
    }
    std::vector<int> wr_clock_of;
    bool shared_clock = false;
    {
      std::vector<std::string> clocks;
      for (const auto& p : port_vector) {
        if (p.rdport || (p.addr.is_invalid() && p.din.is_invalid() && p.enable.is_invalid())) {
          continue;
        }
        const int j = static_cast<int>(clocks.size());
        clocks.push_back(single_clock || p.clock.is_invalid() ? std::string{} : clock_expr(p.clock));
        const auto first = std::find(clocks.begin(), clocks.end(), clocks.back());
        wr_clock_of.push_back(static_cast<int>(first - clocks.begin()));
        shared_clock = shared_clock || wr_clock_of.back() != j;
      }
    }
    if (!single_clock && shared_clock) {
      // Which ports share a clock is part of the shape, written as runs: `_ck0x2_2` for ports 0 and 1 together, 2 alone.
      name += "_ck";
      for (size_t j = 0; j < wr_clock_of.size();) {
        auto end = j + 1;
        while (end < wr_clock_of.size() && wr_clock_of[end] == wr_clock_of[j]) {
          ++end;
        }
        absl::StrAppend(&name, j == 0 ? "" : "_", wr_clock_of[j], end - j > 1 ? absl::StrCat("x", end - j) : std::string{});
        j = end;
      }
    }

    // tech/rtl ships a fixed wrapper family; for any other (R,W,clock) shape
    // (e.g. a register file reading out all entries, or a multi-clock RF)
    // generate the wrapper module inline instead of `include`ing a missing file.
    // Dedup per file so two same-shape memories do not re-define the module.
    if (mem_wrappers_emitted_.insert(name).second) {
      if (image) {
        auto wrapper = gen_mem_wrapper(name, eff_rd, wr_clock_of, single_clock, no_collision_bypass);
        // A macro boundary remains opaque to synthesis even without an RTL writer.
        // Simulators ignore the attribute and execute the full behavioral model.
        auto module_pos = wrapper.find("module ");
        wrapper.insert(module_pos, "`ifndef LIVEHD_FORMAL_MEMORY_MODEL\n(* blackbox, keep *)\n`endif\n");
        auto params_end = wrapper.find(")\n  (");
        wrapper.insert(params_end, ", parameter INIT_FILE=\"\", INIT_RADIX=16");
        auto storage_end = wrapper.find("reg [BITS-1:0] data[SIZE-1:0];\n");
        storage_end += std::string_view("reg [BITS-1:0] data[SIZE-1:0];\n").size();
        wrapper.insert(storage_end,
                       "generate if (INIT_FILE != \"\") begin:BLOCK_LOAD\n"
                       "if (INIT_RADIX == 16) begin:BLOCK_LOAD_HEX\n"
                       "  initial $readmemh(INIT_FILE, data);\n"
                       "end else begin:BLOCK_LOAD_BIN\n"
                       "  initial $readmemb(INIT_FILE, data);\n"
                       "end\nend endgenerate\n");
        fout->prepend(wrapper);
      } else if (have_wrapper) {
        fout->prepend(absl::StrCat("`include \"", name, ".v\" \n"));
      } else {
        fout->prepend(gen_mem_wrapper(name, eff_rd, wr_clock_of, single_clock, no_collision_bypass, !lane_parameters.empty()));
      }
    }
    fout->append(absl::StrCat(name));

    std::string parameters;
    bool first_entry = true;

    parameters = absl::StrCat(parameters, first_entry ? " " : " ,", ".LATENCY_0(", mem_type, ")");
    first_entry = false;
    parameters = absl::StrCat(parameters, first_entry ? "" : " ,", ".BITS(", mem_bits, ")");
    parameters = absl::StrCat(parameters, first_entry ? "" : " ,", ".SIZE(", mem_size, ")");
    parameters = absl::StrCat(parameters, first_entry ? "" : " ,", ".WENSIZE", "(", mem_wensize, ")");
    parameters += lane_parameters;
    // An unsized decimal is a signed 32-bit number, so a larger matrix goes out
    // as a sized literal, exactly like INIT.
    const auto matrix_text = [&](const auto& matrix) {
      const bool unsized = matrix.is_just_i64() && !matrix.is_negative() && matrix.to_just_i64() <= std::numeric_limits<int32_t>::max();
      return unsized ? std::to_string(matrix.to_just_i64()) : const_to_verilog(matrix, std::max(1, eff_rd * eff_wr), true);
    };
    {
      // The wrapper's FWD parameter is the per-(read,write) matrix.
      std::string fwd_txt = "0";
      if (!mem_fwd_dpin.is_invalid()) {
        const auto& fv = const_of(mem_fwd_dpin);
        fwd_txt = matrix_text(fv);
      }
      parameters = absl::StrCat(parameters, first_entry ? "" : " ,", ".FWD", "(", fwd_txt, ")");
    }
    if (!mem_undef_dpin.is_invalid()) {
      // ordering="none": the same matrix shape saying "this collision reads x".
      // Emitted only when non-zero (tolg drives the pin only then), so every
      // netlist that predates the mode is byte-identical.
      const auto& uv = const_of(mem_undef_dpin);
      std::string undef_txt = matrix_text(uv);
      parameters = absl::StrCat(parameters, first_entry ? "" : " ,", ".UNDEF", "(", undef_txt, ")");
    }
    if (!mem_reset_dpin.is_invalid()) {
      // Unreachable by construction (a `reset` diverts the cell to the inline
      // path above); fail closed rather than drop the reset.
      livehd::diag::err("inou.cgen", "mem-malformed", "internal")
          .msg("memory {} carries a whole-array `reset` but reached the cgen_memory_* wrapper path, which has no reset port", debug_name(node))
          .fatal();
      return;
    }
    if (image) {
      parameters = absl::StrCat(parameters, " ,.INIT_FILE(\"", absl::CEscape(image->path), "\") ,.INIT_RADIX(", image->radix, ")");
    } else if (!mem_init_dpin.is_invalid()) {
      // Power-on contents ride the wrapper's INIT parameter (packed, entry 0
      // in the low BITS); only the single-clock wrappers carry it.
      if (!single_clock) {
        livehd::diag::err("inou.cgen", "mem-multiclock-init", "unsupported")
            .msg("memory {} init contents are not supported on multiclock memories yet", debug_name(node))
            .fatal();
        return;
      }
      // The same pin is the RUNTIME reset-value bus when `reset` is driven
      // (see the initbus above); a Verilog parameter can only take a literal,
      // so say so instead of reading a wire as if it were a constant.
      if (!mem_init_dpin.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} should have a constant for init not {}", debug_name(node), debug_name(mem_init_dpin.get_master_node()))
            .fatal();
        return;
      }
      parameters = absl::StrCat(parameters, " ,.INIT_EN(1) ,.INIT(", const_to_verilog(const_of(mem_init_dpin)), ")");
    }
    fout->append(" #(", parameters, ") ");

    fout->append(iname, "(\n");

    first_entry = true;
    if (single_clock) {
      // An async ROM has no clocked behavior. The shared wrapper still
      // declares clk for its synchronous variant; tie that unused input off.
      fout->append(absl::StrCat(".clk(", base_clock_dpin.is_invalid() ? "1'b0" : clock_expr(base_clock_dpin), ")\n"));
      first_entry = false;
    }

    auto n_rd_pos = 0;
    auto n_wr_pos = 0;
    for (auto& p : port_vector) {
      if (p.addr.is_invalid() && p.din.is_invalid() && p.enable.is_invalid()) {
        // A phantom slot holding only the shared clock_pin (pid 2 lands in
        // port 0's clock field even when port 0 was never minted).
        continue;
      }
      if (p.rdport) {
        if (p.addr.is_invalid() || p.enable.is_invalid() || (mem_type != 0 && p.clock.is_invalid())) {
          livehd::diag::err("inou.cgen", "mem-malformed", "internal").msg("memory {} read port is not correctly configured", debug_name(node)).fatal();
        }
        fout->append(absl::StrCat(first_entry ? "  .rd_addr_" : "  ,.rd_addr_", n_rd_pos, "(", get_wire_or_const(p.addr, mem_addr_bits, true), ")\n"));
        first_entry = false;

        fout->append("  ,.rd_enable_", std::to_string(n_rd_pos), "(", get_wire_or_const(p.enable, 1, true), ")\n");
        if (!single_clock) {
          fout->append("  ,.rd_clock_", std::to_string(n_rd_pos), "(", clock_expr(p.clock), ")\n");
        }
        // The dout driver pin for read port N is pid (n_wr_ports + N) — the
        // convention resolve_memory uses in lgyosys_tolg (`wrports + rdport`).
        // Enumerating all out pins here would wire every dout to every port.
        const auto dout_pid = memory_read_output(n_wr_ports, n_rd_pos);
        if (live_dout_pids.contains(dout_pid)) {
          auto dout_dpin = node.get_driver_pin(dout_pid);  // find only
          fout->append("  ,.rd_dout_", std::to_string(n_rd_pos), "(", get_wire_or_const(dout_dpin), ")\n");
        }
        ++n_rd_pos;
      } else {
        if (p.addr.is_invalid() || p.enable.is_invalid() || p.clock.is_invalid() || p.din.is_invalid()) {
          livehd::diag::err("inou.cgen", "mem-malformed", "internal").msg("memory {} write port is not correctly configured", debug_name(node)).fatal();
        }
        fout->append(
            absl::StrCat(first_entry ? "  .wr_addr_" : "  ,.wr_addr_", std::to_string(n_wr_pos), "(", get_wire_or_const(p.addr, mem_addr_bits, true), ")\n"));
        first_entry = false;

        // A memory write enable is one bit PER lane. A constant full-word
        // enable therefore has to land at WENSIZE (e.g. 2'b11), not at the
        // scalar control width used by read-enable. Narrowing it to 1 silently
        // disabled every lane above lane zero.
        fout->append("  ,.wr_enable_", std::to_string(n_wr_pos), "(", port_text(p.enable, std::max(mem_wensize, 1)), ")\n");
        if (!single_clock) {
          fout->append("  ,.wr_clock_", std::to_string(n_wr_pos), "(", clock_expr(p.clock), ")\n");
        }
        fout->append("  ,.wr_din_", std::to_string(n_wr_pos), "(", port_text(p.din, mem_bits), ")\n");
        ++n_wr_pos;
      }
    }
    I(n_rd_pos == n_rd_ports);
    I(n_wr_pos == n_wr_ports);

    // Tie off the dummy port of a read-less memory (dout is left unconnected).
    if (n_rd_ports == 0) {
      fout->append(first_entry ? "  .rd_addr_0(1'b0)\n" : "  ,.rd_addr_0(1'b0)\n");
      first_entry = false;
      fout->append("  ,.rd_enable_0(1'b0)\n");
    }

    fout->append(");\n");
  } else {  // array
    // Distinct storage name: a zero-write-port array (ROM) puts its dout on
    // driver pid 0, whose wire is named after the node — `iname` itself.
    const auto aname = get_scaped_name(absl::StrCat(unquote_prp_name(iraw), "_data"));
    fout->append(absl::StrCat("reg [", mem_bits - 1, ":0] ", aname, "[", mem_size - 1, ":0];\n"));

    fout->append("always_comb begin\n");
    if (!mem_init_dpin.is_invalid()) {
      // Per-cycle default = the init contents (entry 0 in the low bits,
      // row-major); writes below override (forwarding semantics).
      // With a `reset` condition the SAME pin is a runtime reset-value BUS
      // instead, and this always_comb form has nowhere to put it: refuse
      // explicitly rather than read the wire as a constant (which used to
      // silently seed every entry with 0).
      if (!mem_init_dpin.is_const()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal")
            .msg("memory {} array init must be a constant, not {}", debug_name(node), debug_name(mem_init_dpin.get_master_node()))
            .fatal();
        return;
      }
      const auto& init_val = const_of(mem_init_dpin);
      const auto mask = Dlop::get_mask_value(mem_bits);
      for (int i = 0; i < mem_size; ++i) {
        auto entry = init_val.sra_op(*Dlop::create_integer(static_cast<int64_t>(i) * mem_bits))->and_op(*mask);
        fout->append(aname, "[", std::to_string(i), "] = ", const_to_verilog(*entry), ";\n");
      }
    } else {
      // Each always_comb owns its loop counter. Sharing a module-scope
      // integer makes different arrays drive the same procedural variable.
      fout->append("for (integer mem_loop_i=0;mem_loop_i < ", std::to_string(mem_size), ";mem_loop_i = mem_loop_i + 1) begin\n");
      fout->append(aname, "[mem_loop_i] = 'b0;\n");
      fout->append("end\n");
    }

    // Program order: read r sees the writes its `fwd` row selects, a PREFIX
    // of the write ports (upass.tolg mints the read ports in program order,
    // so the prefixes never shrink). Interleave each read after its prefix.
    std::vector<std::string> write_stmts;
    for (const auto write : accesses.writes) {
      const auto& p = port_vector[write];
      if (p.addr.is_invalid() || p.din.is_invalid()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal").msg("memory {} write port is not correctly configured", debug_name(node)).fatal();
      }
      auto din_name = port_text(p.din, mem_bits);
      auto write_stmt = absl::StrCat(aname, "[", get_wire_or_const(p.addr, mem_addr_bits, true), "] = ", din_name, ";\n");
      if (p.enable.is_invalid()) {
        write_stmts.emplace_back(absl::StrCat("  ", write_stmt));
      } else {
        write_stmts.emplace_back(absl::StrCat("  if (", get_wire_or_const(p.enable, 1, true), ") begin \n    ", write_stmt, "end\n"));
      }
    }
    size_t emitted = 0;
    auto n_rd_pos = 0;
    for (const auto read : accesses.reads) {
      const auto& p = port_vector[read];
      if (p.addr.is_invalid()) {
        livehd::diag::err("inou.cgen", "mem-malformed", "internal").msg("array {} read port is not correctly configured", debug_name(node)).fatal();
      }
      size_t prefix = write_stmts.size();  // no matrix: every write is seen
      if (!mem_fwd_dpin.is_invalid()) {
        const auto row = Memory_forwarding_row(const_of(mem_fwd_dpin), static_cast<int>(write_stmts.size()), n_rd_pos).prefix();
        if (!row) {
          livehd::diag::err("inou.cgen", "mem-ordering", "unsupported")
              .msg("array {} read port {} has a forwarding row that is not a write prefix", debug_name(node), n_rd_pos)
              .fatal();
          return;
        }
        prefix = static_cast<size_t>(*row);
      }
      if (prefix < emitted) {
        livehd::diag::err("inou.cgen", "mem-ordering", "unsupported")
            .msg("array {} read port {} sees fewer writes than an earlier read port (not program order)", debug_name(node), n_rd_pos)
            .fatal();
      }
      for (; emitted < prefix; ++emitted) {
        fout->append(write_stmts[emitted]);
      }
      // Same dout convention as type 0/1: read port N drives pid (n_wr_ports + N).
      const auto dout_pid = memory_read_output(n_wr_ports, n_rd_pos);
      ++n_rd_pos;
      if (!live_dout_pids.contains(dout_pid)) {
        continue;  // read port nothing consumes: no net to drive
      }
      auto dout_dpin = node.get_driver_pin(static_cast<hhds::Port_id>(dout_pid));  // find only
      auto dest_name = get_wire_or_const(dout_dpin);

      auto read_stmt = absl::StrCat(dest_name, " = ", aname, "[", get_wire_or_const(p.addr, mem_addr_bits, true), "];\n");
      if (p.enable.is_invalid()) {
        fout->append("  ", read_stmt);
      } else {
        fout->append("  if (", get_wire_or_const(p.enable, 1, true), ") begin \n");
        fout->append("    ", read_stmt);
        fout->append("end\n");
      }
    }
    for (; emitted < write_stmts.size(); ++emitted) {
      fout->append(write_stmts[emitted]);
    }

    fout->append("end\n");
  }
}

void Cgen_verilog::process_mux(std::shared_ptr<File_output> fout, const hhds::Node_class& node) {
  note_src(fout, node);
  // INDEXED, not just iterated: the case label of arm i is its ordinal, so
  // this needs random access. The walk itself is read-only (no graph
  // mutation between here and the last use), but a lazy range has no
  // operator[], so take the pin snapshot -- one small vector, same
  // ascending-sink-port order inp_edges() gave.
  auto ordered_inp = node.inp_pins_snapshot();
  I(ordered_inp.size() > 2);  // at least 0 + 1 + 2

  auto sel_expr = get_expression(ordered_inp[0].get_driver_pin());
  auto dpin_dest = node.get_driver_pin(0);
  auto dest_var_it = pin2var.find(dpin_dest.get_class_index());
  I(dest_var_it != pin2var.end());
  auto dest_var = dest_var_it->second;

  auto mux2vec_it = mux2vector.find(node.get_class_index());
  if (mux2vec_it == mux2vector.end()) {
    if (ordered_inp.size() == 3) {  // if-else
      fout->append("   if (", sel_expr, ") begin\n");
      fout->append("     ", dest_var, " = ", get_expression(ordered_inp[2].get_driver_pin()), ";\n");
      fout->append("   end else begin\n");
      fout->append("     ", dest_var, " = ", get_expression(ordered_inp[1].get_driver_pin()), ";\n");
      fout->append("   end\n");
    } else {
      fout->append("   case (", sel_expr, ")\n");
      auto sel_bits = bits_of(ordered_inp[0].get_driver_pin());
      for (auto i = 1u; i < ordered_inp.size(); ++i) {
        fout->append("     ", std::to_string(sel_bits), "'d", std::to_string(i - 1));
        fout->append(" : ", dest_var, " = ", get_expression(ordered_inp[i].get_driver_pin()), ";\n");
      }
      size_t num_cases = size_t{1} << sel_bits;
      if (num_cases > ordered_inp.size() - 1) {
        // The import path runs Yosys `setundef -zero` for deterministic RTL
        // semantics. Reintroducing X on sparse mux defaults makes regenerated
        // Verilog strictly less defined than the reference netlist and breaks
        // LEC for byte-enable update chains.
        fout->append("       default: ", dest_var, " = '0;\n");
      }
      fout->append("   endcase\n");
    }
  }
}

// A parallel case on individual predicates preserves the one-hot contract.
void Cgen_verilog::process_hotmux(std::shared_ptr<File_output> fout, const hhds::Node_class& node) {
  note_src(fout, node);
  const auto inputs = livehd::graph_util::hotmux_inputs(node);
  auto dest_var_it = pin2var.find(node.get_driver_pin(0).get_class_index());
  I(dest_var_it != pin2var.end());
  const auto& dest_var = dest_var_it->second;
  fout->append("   unique case (1'b1)\n");
  for (const auto& [control, value] : inputs.arms) {
    // `!= 1'b0`, never the bare expression: Verilog widens the case EXPRESSION
    // and every case ITEM to the widest of them, so a control wider than one
    // bit would be compared against 1 rather than tested for non-zero -- which
    // is what the cell means and what every other backend (ABC, LLVM, the Slop
    // simulator, the SMT encoders) implements. A one-bit control is unchanged.
    fout->append("     (", get_expression(control), ") != 1'b0 : ", dest_var, " = ");
    fout->append(get_expression(value), ";\n");
  }
  fout->append("     default: ", dest_var, " = ", inputs.fallback.is_invalid() ? "'h0" : get_expression(inputs.fallback), ";\n");
  fout->append("   endcase\n");
}

std::string Cgen_verilog::build_simple_expr(std::shared_ptr<File_output> fout, const hhds::Node_class& node) {
  auto dpin = node.get_driver_pin(0);
  auto op = type_op_of(node);
  I(!Ntype::has_multiple_driver_pins(op));

  std::string final_expr;

  if (op == Ntype_op::Sum) {
    std::string add_seq;
    std::string sub_seq;
    // One unsigned operand makes the WHOLE Verilog expression unsigned, so a
    // signed sibling zero-extends: `a + b` with `input [7:0] a; input signed
    // [7:0] b` returned 255 for a=0, b=-1 where the LGraph value is -1. Ports
    // now carry their declared sign (they used to be a blanket `input signed`
    // compensated by a to_positive Get_mask), so read the unsigned ones as the
    // non-negative signed values they are.
    // A NEGATIVE constant operand is a signed operand too (mixes_operand_signs
    // skips constants): beside an unsigned operand the expression was unsigned
    // and `rem - (-1)` zero-extended the -1 into +1023 (random Pyrope
    // round-trip fuzz, 2026-10-08).
    bool negative_constant = false;
    bool unsigned_operand = false;
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      negative_constant |= drv.is_const() && const_of(drv).is_negative();
      unsigned_operand |= !drv.is_const() && !operand_reads_signed(drv);
    }
    const bool mixed_signs = mixes_operand_signs(node) || (negative_constant && unsigned_operand);
    const int result_bits = bits_of(dpin);
    const bool result_uns = is_unsign(dpin);
    bool signed_arithmetic = negative_constant;
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      signed_arithmetic |= operand_reads_signed(drv);
    }
    bool saw_context_constant = false;
    bool cut_constant = false;  // an unsigned constant lost bits above the result's width
    auto sum_expr = [&](const hhds::Pin_class& operand_pin) {
      if (!operand_pin.is_const() || result_bits <= 0) {
        return get_expression(operand_pin);
      }
      saw_context_constant = true;
      const auto& c = const_of(operand_pin);
      // A Sum is context-determined by its realized result width. Materialize
      // constants in that context instead of retaining Dlop's signed-magnitude
      // carrier width (1 became 2'sh1 and confused a later Verilog->LGraph
      // round trip beside a u1 predicate). A negative operand stays signed so
      // its two's-complement extension remains arithmetic; a non-negative
      // operand follows the result's declared signedness.
      // Range inference may prove the RESULT non-negative even though an
      // operand is negative (signed(bool) + 2). An unsigned constant would
      // zero-extend that operand before adding. Keep the arithmetic signed
      // and give a positive constant its leading zero bit; cast the result
      // unsigned only after evaluating the sum.
      //
      // A constant spelled SIGNED must also hold its own value: the Sum's text
      // can be re-read in a WIDER context (a division or compare around it),
      // where Verilog sign-extends every operand, and `t0 - 8` with an S4
      // result spelled the 8 as `4'sh8` == -8, so `(t0 - 8) / 8` computed
      // +1 instead of -1 (random Pyrope round-trip fuzz, 2026-10-08).
      const bool spell_unsigned = result_uns && !signed_arithmetic && !c.is_negative();
      int constant_bits = signed_arithmetic ? std::max(result_bits, static_cast<int>(c.get_signed_bits())) : result_bits;
      if (!spell_unsigned) {
        constant_bits = std::max(constant_bits, static_cast<int>(c.get_signed_bits()));
      }
      cut_constant |= spell_unsigned && static_cast<int>(c.get_signed_bits()) - 1 > constant_bits;
      return absl::StrCat("(", const_to_verilog(c, constant_bits, spell_unsigned), ")");
    };
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      const auto raw = sum_expr(drv);
      // Subtraction can produce a signed value from entirely unsigned inputs
      // (for example -a-1). Preserve that sign when the Sum is inlined into
      // division or comparison, where modular unsigned arithmetic is different.
      const auto operand = (mixed_signs || !result_uns) ? signed_operand(drv, raw) : std::string{};
      // Bank parity, not the raw pid: each Sum operand owns a pid, even = added,
      // odd = subtracted (graph/cell.hpp's ONE DRIVER PER SINK PIN block).
      if (Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) == 0) {
        const auto& term = operand.empty() ? raw : operand;
        add_seq = add_seq.empty() ? term : absl::StrCat(add_seq, " + ", term);
      } else {
        const auto& term = operand.empty() ? raw : operand;
        sub_seq = sub_seq.empty() ? term : absl::StrCat(sub_seq, " + ", term);
      }
    }
    if (sub_seq.empty()) {
      final_expr = add_seq;
    } else if (add_seq.empty()) {
      final_expr = absl::StrCat(" -(", sub_seq, ")");
    } else {
      final_expr = absl::StrCat(add_seq, " - (", sub_seq, ")");
    }
    if (result_uns && (signed_arithmetic || cut_constant) && result_bits > 0) {
      // Range inference proved the result non-negative, but the text still
      // computes in signed arithmetic. Inlined beside an unsigned operand the
      // whole Verilog expression goes unsigned and the inner $signed operands
      // zero-extend: `-(... $signed(1'(i2 >>> 5)) << 3) ^ bit` gave 4089 for 9
      // (random Pyrope round-trip fuzz, 2026-10-08). Seal it at its width.
      // A constant cut to the result's width also holds at that width only:
      // `(r + 6) - 6` in two bits spells the second 6 as `2'h2`, and beside a
      // wider sibling the bare text is r + 4.
      final_expr = absl::StrCat("$unsigned(", result_bits, "'(", final_expr, "))");
    } else if (result_uns && saw_context_constant) {
      // The constant above gives the inner expression result_bits of context,
      // so this cast cannot narrow the arithmetic. It does make the proven
      // unsigned landing explicit to a Verilog reader: without it, the direct
      // Slang round trip re-tagged `u1_predicate + 1` signed and sign-extended
      // the 2-bit value 2 into a wider unsigned output as ...1110.
      final_expr = absl::StrCat("$unsigned(", final_expr, ")");
    }
  } else if (op == Ntype_op::Rxor || op == Ntype_op::Popcount) {
    const auto input = livehd::graph_util::get_driver_of_sink_name(node, "a");
    const int count = livehd::graph_util::reduction_count(node);
    if (count == 0) {
      final_expr = "1'b0";
    } else {
      // A sized cast extends according to the source expression's sign before
      // interpreting the selected low bits as unsigned.
      const auto selected = absl::StrCat("$unsigned(", count, "'(", get_expression(input), "))");
      if (op == Ntype_op::Rxor) {
        final_expr = absl::StrCat("(^", selected, ")");
      } else {
        // Explicitly size every addend: Verilog's one-bit addition would lose
        // carries. A balanced expression keeps wide reductions shallow.
        const int width = std::max(1, static_cast<int>(std::bit_width(static_cast<unsigned>(count))));
        std::vector<std::string> terms;
        for (int bit = 0; bit < count; ++bit) {
          terms.push_back(absl::StrCat(width, "'(1'(", selected, " >> ", bit, "))"));
        }
        while (terms.size() > 1) {
          std::vector<std::string> next;
          for (size_t i = 0; i < terms.size(); i += 2) {
            next.push_back(i + 1 == terms.size() ? terms[i] : absl::StrCat("(", terms[i], " + ", terms[i + 1], ")"));
          }
          terms = std::move(next);
        }
        final_expr = absl::StrCat("$unsigned(", terms.front(), ")");
      }
    }
  } else if (op == Ntype_op::Ror) {
    // Ror is single-bank commutative: every operand owns its own sink pid, so
    // one read-only in-pin walk visits them in ascending-pid order (the order
    // inp_edges() used to promise). One operand reduces bare, several reduce
    // over a concat.
    std::string terms;
    size_t n_terms = 0;
    for (const auto& sink : node.inp_sorted_pins()) {
      auto expr = get_expression(sink.get_driver_pin());
      terms = terms.empty() ? std::move(expr) : absl::StrCat(terms, " | ", expr);
      ++n_terms;
    }
    final_expr = (n_terms == 1) ? absl::StrCat("|", terms) : absl::StrCat("|{", terms, "}");
  } else if (op == Ntype_op::Div || op == Ntype_op::Rem) {
    const auto a = get_driver(find_sink_pin(node, "a"));
    const auto b = get_driver(find_sink_pin(node, "b"));
    auto lhs = get_expression(a);
    auto rhs = get_expression(b);
    // Like a comparison, a quotient gives its inlined arithmetic operands no
    // width context of their own: `(a7 + b16) / 6` was evaluated at the 16-bit
    // LHS width and lost the sum's carry (random Pyrope round-trip fuzz,
    // 2026-10-08). Size each inlined operand at its graph width first.
    // A size cast keeps the inner expression's sign: the unsigned 183 of
    // `(9'shb7 >>> t1)` sized to 8 bits read as -73 and divided signed (random
    // Pyrope round-trip fuzz, 2026-10-09). An unsigned pin lands unsigned.
    const auto sized = [&](const hhds::Pin_class& p, std::string expr) {
      if (!p.is_const() && !pin2var.contains(p.get_class_index()) && bits_of(p) > 0) {
        const auto cast = absl::StrCat(bits_of(p), "'(", expr, ")");
        return is_unsign(p) ? absl::StrCat("$unsigned(", cast, ")") : cast;
      }
      return expr;
    };
    lhs = sized(a, std::move(lhs));
    rhs = sized(b, std::move(rhs));
    // Verilog makes both operands unsigned when either is unsigned. Preserve
    // the LGraph's numeric operand values with a zero-extended signed carrier.
    const bool mixed = mixes_operand_signs(node);
    if (mixed) {
      lhs = signed_operand(a, lhs);
      rhs = signed_operand(b, rhs);
    }
    final_expr = absl::StrCat(lhs, op == Ntype_op::Div ? "/" : "%", rhs);
    // A SIGNED result whose operands both read unsigned is evaluated unsigned
    // by Verilog; its consumers trust the pin's sign, so `rem - (-1)` beside it
    // went unsigned and the -1 became +1023 (random Pyrope round-trip fuzz,
    // 2026-10-08). The value is non-negative and fits the signed width: land it
    // there and read it signed.
    if (!mixed && !is_unsign(dpin) && bits_of(dpin) > 0 && !operand_reads_signed(a)) {
      final_expr = absl::StrCat("$signed(", bits_of(dpin), "'(", final_expr, "))");
    } else if (is_unsign(dpin) && (mixed || operand_reads_signed(a) || operand_reads_signed(b))) {
      // The converse: a SIGNED division landing in a (proven non-negative)
      // unsigned pin. Spliced into an unsigned consumer (the SHL zero pad),
      // Verilog re-evaluated the operands unsigned and -1/2 became 7/2
      // (random Pyrope round-trip fuzz, 2026-10-08). `$unsigned()` takes a
      // self-determined argument, so the division stays signed inside it.
      final_expr = absl::StrCat("$unsigned(", final_expr, ")");
    }
  } else if (op == Ntype_op::Not) {
    auto lhs_dpin = get_driver(find_sink_pin(node, "a"));
    auto lhs = get_expression(lhs_dpin);
    auto var_pre = pin2var.find(dpin.get_class_index());
    if (fout && var_pre != pin2var.end() && var_pre->second != lhs) {
      // Bitwise NOT is evaluated at the node output width. Assign through the
      // destination-width temporary first, so a narrow expression like addr[3:0]
      // becomes 5'b0_addr before ~ is applied.
      fout->append("  ", var_pre->second, " = ", lhs, ";\n");
      lhs = var_pre->second;
    } else if (var_pre == pin2var.end() && bits_of(dpin) > 0 && (bits_of(dpin) != bits_of(lhs_dpin) || is_unsign(dpin) != is_unsign(lhs_dpin))) {
      // INLINED: the same evaluation at the output width and sign, by a size
      // cast instead of a temporary. `~u1` is -1/-2 in LiveHD's unbounded
      // integers; a bare `~g` on a 1-bit unsigned g was 0/1 and made the whole
      // enclosing expression unsigned (random Pyrope round-trip fuzz,
      // 2026-10-08).
      // Parenthesized: yosys parses `~1'(x)` as a cast of size `~1` (-2).
      const auto sized = absl::StrCat("~(", bits_of(dpin), "'(", lhs, "))");
      // `lhs` can read as signed, which would extend an unsigned result with its top bit.
      final_expr = absl::StrCat(is_unsign(dpin) ? "$unsigned(" : "$signed(", sized, ")");
    }
    if (final_expr.empty()) {
      final_expr = absl::StrCat("~", lhs);
    }
  } else if (op == Ntype_op::Set_mask) {
    auto a_dpin = get_driver(find_sink_pin(node, "a"));
    auto a = get_expression(a_dpin);

    {
      auto [range_begin, range_end] = constant_range(node);
      if (range_end > static_cast<int>(bits_of(dpin))) {
        range_end = bits_of(dpin);
      }

      auto value_dpin = get_driver(find_sink_pin(node, "value"));
      auto value = get_expression(value_dpin);

      if (range_begin >= static_cast<int>(bits_of(dpin))) {
        // The write starts past the END of the result — nothing of it lands.
        // (Must be gated on the RESULT width, not the base `a` width: a write
        // above a NARROW base but still inside the result, e.g. `b#[0..=4]=…`
        // then `b#[12]=…`, leaves a zero gap and the insert in the high bits —
        // it must NOT be dropped. Comparing against `a_bits` silently dropped
        // every non-contiguous set.)
        final_expr = a;
      } else {
        std::string a_replaced;
        int32_t value_bits_to_use = static_cast<int32_t>(range_end - range_begin);
        if (value_bits_to_use >= bits_of(value_dpin)) {
          a_replaced = value;
        } else if (value_bits_to_use == 1) {
          a_replaced = absl::StrCat(value, "[0]");
        } else {
          a_replaced = absl::StrCat(value, "[", value_bits_to_use - 1, ":0]");
        }

        auto var_it = pin2var.find(dpin.get_class_index());
        assert(var_it != pin2var.end());
        if (value_bits_to_use < bits_of(dpin)) {
          if (fout && var_it->second != a) {
            note_src(fout, node);
            fout->append("  ", var_it->second, " = ", a, ";\n");
          }
        }
        std::string replace;
        if (range_begin == 0 && range_end >= static_cast<int>(bits_of(dpin))) {
          // Full overwrite of the declared width: no part-select. Load-bearing
          // for a 1-bit destination, which is DECLARED as a scalar reg — a
          // `var[0] = …` select on a scalar is invalid Verilog (abc's per-bit
          // Set_mask reassembly chain starts with exactly this shape).
          replace = " = ";
        } else if (value_bits_to_use == 1) {
          replace = absl::StrCat("[", range_begin, "] = ");
        } else {
          replace = absl::StrCat("[", range_end - 1, ":", range_begin, "] = ");
        }
        if (fout) {
          note_src(fout, node);
          fout->append("  ", var_it->second, replace, value, ";\n");
          return {};
        }
        return absl::StrCat("(", a, ")");  // Set_mask inlining is intentionally conservative.
      }
    }
  } else if (op == Ntype_op::Get_mask) {
    const auto range = constant_range(node);

    auto a_dpin = get_driver(find_sink_pin(node, "a"));
    auto a_bits = bits_of(a_dpin);
    auto a = get_expression(a_dpin);
    // Scalar declarations cannot be indexed, including their sign bit. Lazy:
    // most branches below never need it, and with an unknown width (a_bits==0)
    // the eager form would build a bogus `a[-1]`.
    auto sign_bit = [&] { return a_bits == 1 ? a : absl::StrCat(a, "[", a_bits - 1, "]"); };
    if (unsigned_mask_identity(node)) {
      // The size cast supplies the arithmetic context that the removed
      // temporary would have provided. A named unsigned net already has it.
      final_expr = pin2var.contains(a_dpin.get_class_index()) ? a : absl::StrCat("$unsigned(", a_bits, "'(", a, "))");
    } else if (a_dpin.is_const()) {
      // A bit-select of a CONSTANT operand: get_expression returns a parenthesized
      // literal `(N'sb1?...)`, and appending `[hi:lo]` produces invalid Verilog — a
      // part-select of a parenthesized constant, often out of range (slang rejects
      // it: "select expression is not allowed here"; the verification.html
      // InvalidSelectExpression / "lhd lec ERROR" category). The select is fully
      // determined at generation time, so apply the mask to the constant directly
      // and emit the resulting literal (the value cprop would have folded to).
      final_expr = const_to_verilog(livehd::eval_get_mask(const_of(a_dpin), range.first, range.second));
    } else {
      auto [range_begin, range_end] = range;
      int32_t a_bits_to_use = static_cast<int32_t>(range_end - range_begin);
      if (a_bits_to_use > bits_of(dpin)) {
        range_end = bits_of(dpin) + range_begin;
      }

      int out_bits = bits_of(dpin);

      // a_bits == 0 means the driver width is unknown (no bits attr): the
      // sign-replicate / extend forms below would fabricate a[-1], so they are
      // all gated on a_bits > 0 and the width-agnostic part-select forms at the
      // bottom take over.
      if (a_bits > 0 && range_begin >= static_cast<int>(a_bits)) {
        // Entirely above the driver: zero-extend unsigned and sign-extend signed.
        if (is_unsign(a_dpin)) {
          final_expr = absl::StrCat("{", range_end - range_begin, "{1'b0}}");
        } else {
          final_expr = absl::StrCat("{", range_end - range_begin, "{", sign_bit(), "}}");
        }
      } else if (a_bits > 0 && range_end > static_cast<int>(a_bits) && range_begin == 0) {
        // Pure widening: let the assignment context extend the bare net per its
        // declared signedness (sign-extend a signed net, zero-extend unsigned).
        // Letting the assignment perform the extension avoids manufacturing a
        // part-select and preserves the net's declared signedness.
        final_expr = a;
      } else if (a_bits > 0 && range_end > static_cast<int>(a_bits)) {
        // Straddling slice: high part = sign replication, low part = a
        // part-select. Unsigned values zero-fill; signed values replicate the
        // declared msb.
        if (is_unsign(a_dpin)) {
          auto decl_msb = a_bits - 1;
          if (decl_msb >= range_begin) {
            final_expr = absl::StrCat("{{", range_end - a_bits, "{1'b0}},", a, "[", decl_msb, ":", range_begin, "]}");
          } else {
            final_expr = absl::StrCat("{", range_end - range_begin, "{1'b0}}");
          }
        } else {
          auto top = absl::StrCat("{{", range_end - a_bits, "{", sign_bit(), "}}");
          final_expr = absl::StrCat(top, ",", a, "[", a_bits - 1, ":", range_begin, "]}");
        }
      } else if (range_begin == 0 && range_end >= out_bits) {
        final_expr = a;
      } else if (a_bits_to_use == 1) {
        if (a_bits > 0 && range_begin >= a_bits) {
          final_expr = is_unsign(a_dpin) ? "1'b0" : sign_bit();
        } else {
          // Same scalar rule as the bit-list branch above: a 1-bit net is a
          // scalar declaration and `a[0]` is not legal Verilog on it.
          final_expr = a_bits == 1 && range_begin == 0 ? a : absl::StrCat(a, "[", range_begin, "]");
        }
      } else {
        final_expr = absl::StrCat(a, "[", range_end - 1, ":", range_begin, "]");
      }
    }
  } else if (op == Ntype_op::Sext) {
    auto a_dpin = get_driver(find_sink_pin(node, "a"));
    auto lhs = get_expression(a_dpin);
    auto pos_dpin = get_driver(find_sink_pin(node, "b"));
    if (pos_dpin.is_const()) {
      const auto& lpos = const_of(pos_dpin);
      if (lpos.is_just_i64()) {
        // Keep bits [pos-1:0] and let the assignment context sign-extend. The
        // select has to respect how the OPERAND was declared, not bits_of:
        //   * a constant operand renders as a parenthesized literal, and
        //     `(4'sh3)[0:0]` is not a legal Verilog select -- fold instead;
        //   * a 1-bit operand is a SCALAR reg, and `x[0:0]` on it is rejected by
        //     slang as "scalar type cannot be indexed" (this was live on the
        //     vloghammer expression_00064 round trip: yosys read the regen .v
        //     fine, so lgcheck passed while `lhd lec` could not even load it);
        // (A second bullet here described an unsigned Get_mask net declared a
        // bit NARROWER than bits_of. That convention is gone: decl_bits_of is
        // now `bits_of(dpin)` and add_to_pin2var no longer subtracts, because
        // `bits` is the literal container width for signed and unsigned alike.)
        // A select that covers the whole declared width is a no-op either way.
        const auto keep = lpos.to_just_i64();
        const auto decl = decl_bits_of(a_dpin);
        if (a_dpin.is_const()) {
          // The Sext CELL's `b` is the kept bit COUNT, while Dlop::sext_op takes
          // the sign-bit POSITION (see upass_tolg's lower_sext) -- hence keep-1.
          // The int overload is hlop-internal; the public one takes the position
          // as a Dlop (same idiom as upass/bitwidth/wrap_sat.hpp).
          const auto& value = const_of(a_dpin);
          // A signed X pattern must explicitly retain every independent bit
          // below the sign. Canonicalizing first can collapse it to 1'sb?.
          if (keep > 0 && keep <= value.get_signed_bits() && value.unknown_bit_test(static_cast<int>(keep) - 1)) {
            final_expr = const_to_verilog(value, static_cast<int>(keep), false);
          } else {
            final_expr = const_to_verilog(*value.sext_op(*Dlop::create_integer(static_cast<int>(keep) - 1)));
          }
        } else if (keep <= 0) {
          final_expr = lhs;
        } else if (decl > 0 && keep > decl) {
          // Widen before changing signedness.  A bare unsigned RHS is
          // zero-extended by the signed destination's assignment context; a
          // signed RHS is sign-extended.  Casting the narrow value first would
          // instead reinterpret its current msb as a sign and then extend it
          // (u3 3'b111 -> -1 rather than the required widened +7).
          final_expr = lhs;
        } else if (decl <= 1 || keep == decl) {
          // Sext is also the explicit finite-vector signed reinterpretation
          // used by the Yosys reader. An unsigned one-bit/full-width source is
          // not a no-op here: $signed(1'b1) is -1 in unlimited LGraph terms.
          final_expr = is_unsign(a_dpin) ? absl::StrCat("$signed(", lhs, ")") : lhs;
        } else {
          // A Verilog part-select is unsigned regardless of its base. Cast the
          // kept finite vector before the surrounding context widens it.
          final_expr = absl::StrCat("$signed(", lhs, "[", keep - 1, ":0])");
        }
      }
    }
    if (final_expr.empty()) {
      auto bits = bits_of(pos_dpin);
      auto pos_expr = get_expression(pos_dpin);
      final_expr = absl::StrCat(lhs, "& ((1'sh", bits, " << ", pos_expr, ")-1)");
    }
  } else if (op == Ntype_op::LT || op == Ntype_op::GT) {
    std::vector<std::string> lhs;
    std::vector<std::string> rhs;
    // The result is always bool01; its sign says nothing about the inputs.
    // Preserve explicit Get_mask zero-extension and compare operand VALUES.
    const bool signed_compare = mixes_operand_signs(node);
    const auto cmp_expr = [&](hhds::Pin_class cmp_dpin) {
      auto expr = get_expression(cmp_dpin);
      // A comparison provides no result-width context to arithmetic operands.
      // Preserve the graph's full value before Verilog self-determines it from
      // its leaves (u20*u20 needs 40 bits even when compared with u20+u20).
      if (!cmp_dpin.is_const() && !pin2var.contains(cmp_dpin.get_class_index()) && bits_of(cmp_dpin) > 0) {
        expr = sized_value(cmp_dpin, expr);
      }
      return signed_compare ? signed_operand(cmp_dpin, expr) : expr;
    };
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      if (Ntype::get_sink_name(op, sink.get_port_id()) == "as") {
        lhs.emplace_back(cmp_expr(drv));
      } else {
        rhs.emplace_back(cmp_expr(drv));
      }
    }
    std::string cmp = (op == Ntype_op::GT) ? " > " : " < ";
    for (const auto& l : lhs) {
      for (const auto& r : rhs) {
        if (final_expr.empty()) {
          final_expr = absl::StrCat(l, cmp, r);
        } else {
          final_expr = absl::StrCat(final_expr, " && ", l, cmp, r);
        }
      }
    }
  } else if (op == Ntype_op::SHL) {
    auto val_dpin = get_driver(find_sink_pin(node, "a"));
    auto val_expr = get_expression(val_dpin);

    // Verilog `a << b` is self-determined by `a`'s width: a narrow left operand
    // (e.g. a 1-bit const `1`, or a 1-bit signal) shifts WITHIN that narrow
    // width and loses the high bits before the surrounding context (`~`, `&`)
    // can widen it. That silently corrupts a dynamic bit-write RMW mask
    // (`~(1<<idx)` for `data[idx]=…` zero-extends to all-but-low-bits instead
    // of all-but-bit-idx). Pad the left operand to this node's full inferred
    // width (and force unsigned) so the shift happens at the correct width.
    //
    // Widen via this CONTEXT-determined OR, NOT a concatenation `{{N{1'b0}},val}`.
    // A concat makes `val` self-determined, so an inlined arithmetic operand (a
    // single-fanout `a+b` folded inline) would be evaluated at its own narrow
    // operand width and WRAP before the zero-pad — e.g. `(in1+in2+7) << 1` would
    // truncate the sum to 8 bits. The OR's context width propagates into the add.
    // ...but a ZERO pad is only right for an UNSIGNED operand. Padding a signed
    // value with `{N{1'b0}}` also turns the OR unsigned, so the operand
    // zero-extends and a negative left operand comes out POSITIVE: `sa << 0`
    // with sa = 3'sb100 (-4) emitted 16'h0004 instead of 16'hfffc. Widen with a
    // SIGNED zero and an explicitly signed operand instead — the OR is still
    // context-determined (so an inlined `a+b` operand still evaluates at the
    // full width, which is why the OR form was chosen over a concat), but now
    // the extension is a sign extension. Same operand-signedness question the
    // SRA branch below answers, hence the shared operand_reads_signed.
    auto obits = bits_of(node.get_driver_pin(0));
    // The signed form below wraps the operand in `$signed(...)`, whose argument is
    // SELF-determined. That is exact for text that already carries the operand's
    // full width -- a declared variable (declared at bits_of) or a constant
    // literal -- but WRONG for an inlined multi-operand expression, which
    // self-determines at its own narrower natural width: `(10'sh12c + in1 - in2)`
    // inlines as 10 bits, so 555 re-read as signed-10 is -469. Only take the
    // signed path when the operand is self-contained; an inlined expression keeps
    // the context-determined unsigned pad it has always had.
    bool operand_is_self_contained = val_dpin.is_const() || pin2var.contains(val_dpin.get_class_index());
    const bool dest_declared_signed = pin2var.contains(dpin.get_class_index()) && !pin2var_unsigned_.contains(dpin.get_class_index());
    if (!operand_is_self_contained && operand_reads_signed(val_dpin) && dest_declared_signed) {
      // An INLINED signed operand is the hard case: it is not self-contained, so
      // `$signed()` would re-read it at its own narrow width, but the unsigned
      // pad zero-extends a negative value (`(sb - sa) << ub` shifted +251 where
      // the RTL says -1). Land it in this node's own destination first — that
      // variable is declared at `obits` AND signed, so the assignment does the
      // sign extension by declaration instead of by text width. Same trick the
      // Not branch below uses to evaluate at the destination width.
      if (auto var_pre = pin2var.find(dpin.get_class_index()); fout && var_pre != pin2var.end()) {
        fout->append("  ", var_pre->second, " = ", val_expr, ";\n");
        val_expr = var_pre->second;
        operand_is_self_contained = true;
      }
    }
    std::string wide_val;
    if (operand_is_self_contained && operand_reads_signed(val_dpin)) {
      wide_val = absl::StrCat("($signed(", std::to_string(obits), "'sb0) | $signed(", val_expr, "))");
    } else if (operand_reads_signed(val_dpin) && bits_of(val_dpin) > 0) {
      // An inlined signed operand with no signed destination to land in (the
      // shift is itself inlined): size it at its graph width first -- the size
      // cast gives the expression that width as its context, like a compare
      // operand -- then sign-extend. The unsigned pad zero-filled it:
      // `(-4) ^ (i0 << 6)`, folded to `((~i0) << 6) | 0x3c`, came out positive
      // (random Pyrope round-trip fuzz, 2026-10-08).
      wide_val = absl::StrCat("($signed(", std::to_string(obits), "'sb0) | $signed(", bits_of(val_dpin), "'(", val_expr, ")))");
    } else {
      wide_val = absl::StrCat("({", std::to_string(obits), "{1'b0}} | ", val_expr, ")");
    }

    // SHL b is single-driver (the one-hot multi-shift `(n<<b0)|(n<<b1)` form
    // was removed).
    // The amount rides a declared variable or a literal, never an inlined
    // expression — create_locals guarantees it (Verilog SELF-determines this
    // position; see the shift-amount pass there).
    const auto amt_dpin = get_driver(find_sink_pin(node, "b"));
    auto amt_expr = get_expression(amt_dpin);
    final_expr = absl::StrCat("(", wide_val, " << ", amt_expr, ")");
    if (operand_reads_signed(amt_dpin)) {
      // A signed count carrier can contain values outside the nonnegative
      // range used to infer this result (notably a lifted loop index). Keep
      // the same result precision as a materialized shift: an enclosing
      // wider AND/NOT must not widen the shift and expose extra high bits.
      final_expr = absl::StrCat(obits, "'(", final_expr, ")");
    }
    if (!operand_reads_signed(val_dpin) && !is_unsign(dpin)) {
      // The zero pad makes this text UNSIGNED, but the result pin is signed and
      // every consumer reads it so (operand_reads_signed trusts the pin). A
      // declared signed destination re-reads it by declaration; an INLINED shift
      // has no such variable, so an unsigned text beside a signed constant made
      // the whole consumer unsigned: `(({N{1'b0}} | 1) << k) ^ (1'sh1)` -- the
      // `^ -1` flip of a comb call kept as an instance -- zero-extended the -1
      // to 1 and flipped bit 0 only. The pad already gives the text its full
      // `obits` width, so `$signed(...)` (self-determined) is the exact
      // reinterpretation a signed declaration would do.
      final_expr = absl::StrCat("$signed(", final_expr, ")");
    }
  } else if (op == Ntype_op::SRA) {
    auto a_dpin = get_driver(find_sink_pin(node, "a"));
    auto val_expr = get_expression(a_dpin);
    auto amt_dpin = get_driver(find_sink_pin(node, "b"));
    auto amt_expr = get_expression(amt_dpin);  // declared: see create_locals
    // Every bit is shifted out: spell the operand's width. Tools that keep a shift
    // amount in 32 bits (yosys) read `b >>> 33'hfffffffe` as a shift by -2.
    if (amt_dpin.is_const() && const_of(amt_dpin).is_just_i64() && bits_of(a_dpin) > 0 && const_of(amt_dpin).to_just_i64() > bits_of(a_dpin)) {
      amt_expr = std::to_string(bits_of(a_dpin));
    }
    // ABC represents a demanded bit of a wide native boundary as a one-bit
    // SRA with a constant amount. Emitting `wide >>> bit` makes Verilog/Yosys
    // evaluate a W-bit shifter before truncating to one bit; thousands of such
    // selectors consumed gigabytes. A named W-bit operand shifted by an
    // in-range constant and landed in one bit is exactly its bit-select,
    // independent of signedness.
    if (bits_of(dpin) == 1 && !a_dpin.is_const() && pin2var.contains(a_dpin.get_class_index()) && amt_dpin.is_const() && const_of(amt_dpin).is_just_i64()) {
      const auto amount = const_of(amt_dpin).to_just_i64();
      if (amount >= 0 && amount < bits_of(a_dpin)) {
        final_expr = bits_of(a_dpin) == 1 ? val_expr : absl::StrCat(val_expr, "[", amount, "]");
        // The PATTERN is the bit either way, but a SIGNED one-bit result is
        // the value 0/-1, and its text is spliced into arithmetic: a bare
        // select reads unsigned (+1), so `(s >>> 2) + y` added 1 instead of -1
        // (random Pyrope round-trip fuzz, 2026-10-08).
        if (!is_unsign(dpin) && bits_of(a_dpin) != 1) {
          final_expr = absl::StrCat("$signed(", final_expr, ")");
        }
      }
    }
    if (final_expr.empty()) {
      // `>>>` is an *arithmetic* (sign-filling) shift only when its left operand
      // is signed IN THE EVALUATION CONTEXT. Verilog makes the whole enclosing
      // expression unsigned if ANY operand is unsigned (e.g. the deliberate SHL
      // zero-extend idiom `({N{1'b0}} | a)`), and that unsigned context
      // propagates DOWN into a context-determined `a >>> amt`, silently turning
      // it into a logical (zero-fill) shift — wrong for negative `a`. A bare
      // `$signed(a) >>> amt` does NOT survive: the shift's left operand is still
      // context-determined, so the enclosing unsigned context wins (verified with
      // iverilog). The fix is to isolate the whole shift in its own SELF-
      // determined signed context — the argument of `$signed(...)` is self-
      // determined — so the sign fill happens at the operand's natural width
      // regardless of how the result is later used. The inner `$signed(val)`
      // forces the left operand signed even when `val`'s text would otherwise read
      // unsigned. Only do this for a genuinely signed operand: `$signed`-wrapping
      // an unsigned value would sign-extend a value that should zero-fill.
      const bool inlined_operand = !a_dpin.is_const() && !pin2var.contains(a_dpin.get_class_index()) && bits_of(a_dpin) > 0;
      if (!operand_reads_signed(a_dpin)) {
        // The shifted operand takes the assignment's width as context: a 10-bit
        // `i0 + ~i2` shifted into an 8-bit net was summed at 9 bits and lost
        // its carry before the shift (random Pyrope round-trip fuzz,
        // 2026-10-08). Size an inlined operand at its graph width.
        // $unsigned: a size cast keeps the inner sign, so `2'((3'sh3) >>> i1)`
        // was the signed -1 and the outer `>>>` sign-filled it to all ones.
        if (inlined_operand) {
          val_expr = absl::StrCat("$unsigned(", bits_of(a_dpin), "'(", val_expr, "))");
        }
        final_expr = absl::StrCat(val_expr, " >>> ", amt_expr);
        // The text is an unsigned (logical) shift; a SIGNED result pin is read
        // signed by every consumer (operand_reads_signed trusts the pin), so
        // spell the non-negative value signed: beside a signed sibling the
        // unsigned text made the enclosing `|` unsigned and zero-extended it
        // (`(-i3 >> i3) | ((49 - i3) >> i3)` read 15 for -1; random Pyrope
        // round-trip fuzz, 2026-10-09).
        if (!is_unsign(dpin)) {
          final_expr = absl::StrCat("$signed({1'b0, (", final_expr, ")})");
        }
      } else {
        // A nested SRA's operand also takes this branch (its inner shift already
        // emitted self-contained signed text), so the outer `>>>` is isolated too
        // and the enclosing unsigned context cannot demote it to a logical shift.
        // `$signed(x)` self-determines x: an INLINED operand (`r0 - i0`, a
        // 9-bit result of two S8s) would be re-read at its 8-bit natural width
        // and wrap before the shift (random Pyrope round-trip fuzz,
        // 2026-10-08). Size it at its graph width first.
        if (inlined_operand) {
          val_expr = absl::StrCat(bits_of(a_dpin), "'(", val_expr, ")");
        }
        final_expr = absl::StrCat("$signed($signed(", val_expr, ") >>> ", amt_expr, ")");
      }
    }
  } else if (op == Ntype_op::Concat) {
    // MSB-first `{lane0, lane1, ...}`. The lane table comes from concat_lanes(),
    // NEVER from inp_edges: a lane's window width rides an explicit const
    // operand (the odd sink pids) precisely because it is not recoverable from
    // the driver -- bits_of is an upper bound bitwidth/cprop are free to narrow,
    // and the value's significant bits are narrower still. Re-deriving a width
    // here would shift every lane ABOVE the one guessed wrong: a silent
    // miscompile, not a build error.
    const auto lanes = livehd::graph_util::concat_lanes(node);
    if (lanes.empty()) {
      // FAIL CLOSED, same argument as the terminal `else` below. Empty means
      // MALFORMED (missing/odd pin, a non-const or non-positive width), never
      // "zero lanes" -- and the empty-final_expr fallbacks at the end of this
      // function would quietly turn it into `'hx`.
      livehd::diag::err("inou.cgen", "concat-malformed", "internal")
          .msg("cell `{}` is a Concat whose lane table could not be decoded", debug_name(node))
          .hint(
              "a Concat's sinks are interleaved (value, width) pairs on p0,p1,p2,...; every odd pid must carry a "
              "positive integer constant")
          .fatal();
      return {};
    }

    // Every lane must land at EXACTLY its window width. Verilog SELF-determines
    // each concatenation operand -- it contributes its OWN width, not the
    // context's -- so a lane one bit too wide or too narrow silently shifts
    // every lane above it. That is why each one is width-adjusted here instead
    // of being pasted in raw.
    auto lane_at_width = [&](const hhds::Pin_class& v, int32_t w) -> std::string {
      if (v.is_const()) {
        // Fold to a literal at the window width: a sized literal cannot take a
        // part-select and an unsized one self-determines at its own width, so
        // neither of the adjust forms below is available for a constant.
        // to_binary() is MSB-first over get_signed_bits() and spells an unknown bit
        // '?' instead of Verilog X. The low w
        // characters ARE the window, and a shorter value replicates its msb --
        // which is exactly `value mod 2^w` for a negative lane (-1 at w=3 is
        // 0b111).
        auto bin = const_of(v).to_binary();
        std::replace(bin.begin(), bin.end(), '?', 'x');
        if (bin.empty()) {
          bin = "0";
        }
        if (static_cast<int32_t>(bin.size()) >= w) {
          bin.erase(0, bin.size() - static_cast<size_t>(w));
        } else {
          const char msb = bin.front();  // copy: the insert below reallocates
          bin.insert(bin.begin(), static_cast<size_t>(w) - bin.size(), msb);
        }
        return absl::StrCat(w, "'b", bin);
      }

      auto expr = get_expression(v);
      int32_t dw = decl_bits_of(v);
      if (dw <= 0) {
        dw = 1;  // no width stamp: add_to_pin2var declares a SCALAR reg
      }
      if (dw == w) {
        return expr;
      }
      if (dw > w) {
        // Truncate. This is NOT a sign question: the window is defined as the
        // LOW w bits, so a negative lane keeps its two's-complement pattern and
        // must not be sign-extended back. dw > w >= 1 implies dw >= 2, so the
        // net is a vector and the part-select is legal (a 1-bit net is declared
        // as a scalar, which cannot be indexed).
        return absl::StrCat(expr, "[", w - 1, ":0]");
      }
      // Widen to w. `value mod 2^w` of a NEGATIVE value IS its two's-complement
      // window, i.e. a sign extension. The pad is chosen by the VALUE's sign
      // (is_unsign), never by how the net happens to be declared -- the two can
      // disagree, and the value is what the window has to reproduce. (The old
      // rationale here appealed to a "narrow unsigned reg" for a signed-pin
      // Get_mask; that narrower declaration no longer exists under the literal
      // width contract. The emitted code is unchanged and still correct: the
      // `_u` net is full width, so its top bit really is the value's sign.
      // Do not "simplify" this to read the declaration -- that shifts every
      // lane above it.)
      const int32_t pad = w - dw;
      if (is_unsign(v)) {
        return absl::StrCat("{", pad, "'b0,", expr, "}");
      }
      const auto sign_bit = (dw == 1) ? expr : absl::StrCat(expr, "[", dw - 1, "]");
      return absl::StrCat("{{", pad, "{", sign_bit, "}},", expr, "}");
    };

    // The emitted `{...}` is ALWAYS sum(w) bits wide. The driver pin's stamped
    // bits is not consulted: the interleaved const sinks carry the INTENDED bit
    // spacing. A narrower driver extends and an over-wide driver is explicitly
    // sliced by lane_at_width, matching the Concat cell's
    // `(value mod 2^window)` semantics. This used to clip the WHOLE concat to
    // `min(bits_of(dpin), total)` and drop MSB lanes; per-lane casts do not.

    std::string body;
    for (const auto& l : lanes) {
      if (!body.empty()) {
        absl::StrAppend(&body, ",");
      }
      // Exactly its declared window: lane_at_width extends a narrower driver
      // and truncates an over-wide one before the surrounding concat is built.
      absl::StrAppend(&body, lane_at_width(l.value, l.width));
    }
    final_expr = absl::StrCat("{", body, "}");
  } else if (op == Ntype_op::EQ) {
    // EQ is all-equal, not Verilog's left-associated (a == b) == c.
    // Cast mixed signs per operand so equality compares integer values.
    const bool mixed_signs = mixes_operand_signs(node);
    std::string first;
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto driver = sink.get_driver_pin();
      auto operand = get_expression(driver);
      if (!driver.is_const() && !pin2var.contains(driver.get_class_index()) && bits_of(driver) > 0) {
        operand = sized_value(driver, operand);
      }
      if (mixed_signs) {
        operand = signed_operand(driver, operand);
      }
      if (first.empty()) {
        first = std::move(operand);
      } else {
        if (!final_expr.empty()) {
          absl::StrAppend(&final_expr, " && ");
        }
        absl::StrAppend(&final_expr, "((", first, ") == (", operand, "))");
      }
    }
  } else if (op == Ntype_op::AttrSet) {
    return {};  // drop
  } else {
    std::string txt_op;
    if (op == Ntype_op::Mult) {
      txt_op = "*";
    } else if (op == Ntype_op::And) {
      txt_op = "&";
    } else if (op == Ntype_op::Or) {
      txt_op = "|";
    } else if (op == Ntype_op::Xor) {
      txt_op = "^";
    }
    // FAIL CLOSED on an op with no lowering here. `I()` alone is NOT enough:
    // it compiles out under NDEBUG (the default `-c opt` build), and the loop
    // below then joins the operands with an EMPTY operator -- a one-input cell
    // emits its first operand VERBATIM, i.e. a Clock_cell would emit its bare
    // `clk_ref` with the gate silently DROPPED, and a two-input one emits
    // syntactically broken text. A dropped clock gate is exactly the silent
    // miscompile class latch support exists to remove, so name it instead.
    if (txt_op.empty()) {
      livehd::diag::err("inou.cgen", "unsupported-cell", "unsupported")
          .msg("cell `{}` ({}) has no Verilog lowering", debug_name(node), Ntype::get_name(op))
          .hint(
              "a Clock_cell reaches here only if a recognizer ran on the compile/emission path -- recognition is "
              "scoped to the formal and sim pipelines. Otherwise this op needs a lowering arm")
          .fatal();
      return {};
    }

    // A mixed-sign expression must stay signed (see the Sum arm). That holds
    // for the bitwise And/Or/Xor too: one unsigned operand makes the whole
    // Verilog expression unsigned, so a signed operand would be ZERO-extended
    // to the context width -- `(s << 5) | u` into an s64 lost the sign of s.
    // The unsigned operand's extra `1'b0` only widens the result by a bit the
    // assignment truncates.
    const bool mixed_signs = mixes_operand_signs(node);
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      if (mixed_signs) {
        auto operand = signed_operand(drv, get_expression(drv));
        final_expr = final_expr.empty() ? operand : absl::StrCat(final_expr, " ", txt_op, " ", operand);
        continue;
      }
      final_expr = add_expression(final_expr, txt_op, drv);
    }
    // ...but that signed form must not be evaluated in an ENCLOSING unsigned
    // expression. A non-negative result (`a & (b ^ -1)` with `a` unsigned) is
    // inlined as an unsigned operand, the enclosing `| u` then makes the whole
    // Verilog expression unsigned, and the narrow signed constant inside
    // (`1'sh1`, the -1) is ZERO-extended: `b ^ -1` flipped only bit 0. The
    // argument of `$unsigned(...)` is self-determined, so the signed evaluation
    // stays in its own context and the non-negative value zero-extends right.
    //
    // Not only a MIXED-sign node: any signed operand (a constant does not count
    // in mixes_operand_signs) evaluates the text signed, `s2 & 4'sh6` with s2 =
    // -2 is 6 only when s2 sign-extends; inside an enclosing unsigned Sum it
    // zero-extended to 2 (random Pyrope round-trip fuzz, 2026-10-08). The
    // size cast keeps a Mult's full product inside the self-determined
    // argument.
    bool any_signed_operand = mixed_signs;
    for (const auto& sink : node.inp_sorted_pins()) {
      any_signed_operand |= operand_reads_signed(sink.get_driver_pin());
    }
    if (any_signed_operand && !operand_reads_signed(node.get_driver_pin(0))) {
      const auto w = bits_of(node.get_driver_pin(0));
      final_expr = w > 0 ? absl::StrCat("$unsigned(", w, "'(", final_expr, "))") : absl::StrCat("$unsigned(", final_expr, ")");
    }
  }

  if (final_expr.empty()) {
    if (op == Ntype_op::Sum || op == Ntype_op::Or || op == Ntype_op::Xor) {
      // Empty variadic nodes can be left behind by cprop/bitwidth on paths
      // where all operands folded away. The Isabelle exporter interprets
      // empty Sum/Or/Xor as the neutral zero value, so Cgen must do the same
      // for RTL/LGraph LEC.
      final_expr = "'0";
    } else {
      Pass::info("likely issue in node:{} that has no compute value", debug_name(node));
      final_expr = "'hx";
    }
  }

  // A wide variadic gate can have thousands of operands even after the
  // inline-depth limit. Verilator limits preprocessor tokens per line.
  // Break only at existing spaces in the generated expression (including
  // the whitespace terminating escaped identifiers), preserving all tokens.
  constexpr size_t line_budget = 4096;
  for (size_t pos = line_budget; pos < final_expr.size(); pos += line_budget) {
    pos = final_expr.find_first_of(" \n", pos);
    if (pos == std::string::npos) {
      break;
    }
    final_expr[pos] = '\n';
  }

  if (has_color(node)) {
    absl::StrAppend(&final_expr, " /* color:", std::to_string(color_of(node)), "*/");
  }

  return final_expr;
}

void Cgen_verilog::process_simple_node(std::shared_ptr<File_output> fout, const hhds::Node_class& node) {
  auto dpin = node.get_driver_pin(0);
  auto final_expr = build_simple_expr(fout, node);
  if (final_expr.empty()) {
    return;
  }

  auto var_it = pin2var.find(dpin.get_class_index());
  if (var_it == pin2var.end()) {
    pin2expr.emplace(dpin.get_class_index(), Expr(final_expr, true));
  } else if (var_it->second != final_expr) {
    note_src(fout, node);
    fout->append("  ", var_it->second, " = ", final_expr, ";\n");
  }
}

std::string Cgen_verilog::sub_instance_name(const hhds::Node_class& node) {
  if (auto child = node.get_subnode_graph(); child && child->get_input_node().attr(livehd::attrs::memory_module).has()) {
    return memory_instance_name(node);
  }
  if (auto it = sub_instance_names_.find(node.get_class_index()); it != sub_instance_names_.end()) {
    return it->second;
  }
  std::string base;
  if (livehd::graph_util::has_name(node)) {
    base = default_instance_name(node);  // explicit RTL instance name
  } else if (auto io = node.get_subnode_io()) {
    // Anonymous instance (partition leaves region wrappers unnamed so the leaf
    // hier names stay transparent): derive a stable, readable name from the
    // module -- not `sub_<nid>`, which churns every recompile. Use the emitted
    // (flat, dot-free) module identifier, never the raw `file.entity` GraphIO
    // name: an escaped dotted instance name reloads as two hierarchy levels and
    // logical_hier_name would drop only `__flat___file`, keeping the entity.
    base = std::string{livehd::graph_util::transparent_instance_prefix} + flat_module_name(io->get_name());
  } else {
    base = default_instance_name(node);
  }
  // De-collide against wires and other instances (two anonymous instances of one
  // module -- e.g. a deduplicated region mapped once and instantiated twice --
  // would otherwise both be `__flat___<module>`).
  auto name = get_unique_decl_name(get_scaped_name(base));
  sub_instance_names_.emplace(node.get_class_index(), name);
  return name;
}

std::string Cgen_verilog::memory_instance_name(const hhds::Node_class& node) {
  if (auto it = memory_instance_names_.find(node.get_class_index()); it != memory_instance_names_.end()) {
    return it->second;
  }

  const std::string raw_storage = default_instance_name(node);
  std::string_view raw = raw_storage;
  // LNAST backtick names and Verilog escaped identifiers carry source syntax
  // that is useful for nets but unnecessary for an instance identifier.
  if (raw.size() >= 2 && raw.front() == '`' && raw.back() == '`') {
    raw.remove_prefix(1);
    raw.remove_suffix(1);
  }
  if (!raw.empty() && raw.front() == '\\') {
    raw.remove_prefix(1);
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) {
      raw.remove_suffix(1);
    }
  }

  // Preserve the storage name reversibly across the cgen_memory_* wrapper.
  // The slang round trip sees the wrapper's internal array as
  //   <instance>.data
  // and native LEC needs to relate that state to the original Memory node. A
  // lossy `.` -> `_` sanitization made distinct dotted tuple fields impossible
  // to recover and left ambiguous same-shape memories unpaired.
  //
  // Encode every byte as hex instead of using an escaped Verilog identifier.
  // Although `\foo.bar ` is legal Verilog, Yosys embeds instance spellings in
  // parameterized hierarchy identifiers where the escape's terminating space
  // becomes an illegal RTLIL character. The `h..._e` envelope is reversible
  // while remaining a plain identifier in both Verilog and RTLIL.
  constexpr char hex[] = "0123456789abcdef";
  std::string encoded;
  const auto source = raw.empty() ? std::string_view{"mem"} : raw;
  encoded.reserve(source.size() * 2);
  for (unsigned char ch : source) {
    encoded.push_back(hex[ch >> 4]);
    encoded.push_back(hex[ch & 0xf]);
  }
  std::string base = absl::StrCat("__lhdmem_h", encoded, "_e");
  auto name = get_unique_decl_name(get_scaped_name(base));
  memory_instance_names_.emplace(node.get_class_index(), name);
  return name;
}

std::string Cgen_verilog::loop_instance_name(const hhds::Node_class& node, const hhds::Subnode_occurrence& occurrence) {
  const Loop_occurrence_key key{node.get_class_index(), occurrence.ordinal()};
  if (auto it = loop_instance_names_.find(key); it != loop_instance_names_.end()) {
    return it->second;
  }
  auto* lib = occurrence.group().target_io().get_library();
  I(lib != nullptr);
  auto base = hhds::format_occurrence_path(*lib, occurrence.path());
  if (base.empty()) {
    base = absl::StrCat("u_", occurrence.group().target_io().get_name(), "__li", occurrence.ordinal());
  }
  auto name = get_unique_decl_name(get_scaped_name(base));
  loop_instance_names_.emplace(key, name);
  return name;
}

void Cgen_verilog::reserve_instance_names(hhds::Graph* graph) {
  for (auto node : graph->body().nodes()) {
    auto op = type_op_of(node);
    if (op == Ntype_op::Sub) {
      const auto group = node.subnode_group();
      if (group.is_loop()) {
        for (const auto occurrence : group.occurrences()) {
          loop_instance_name(node, occurrence);
        }
      } else {
        sub_instance_name(node);  // choose + reserve the (possibly anonymous) name
      }
    } else if (op == Ntype_op::Memory) {
      memory_instance_name(node);  // choose + reserve a simple identifier
    }
  }
}

void Cgen_verilog::create_module_io(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  auto gio = graph->get_io();
  I(gio);

  // Inputs + outputs merged in port_id order for a deterministic module-header
  // declaration order. Ports are emitted by name, so the order is purely
  // textual (stable diffs); correctness does not depend on it.
  absl::flat_hash_set<std::string> pad_outputs;
  absl::flat_hash_set<std::string> pad_inouts;
  absl::flat_hash_set<std::string> pad_hidden;  // the companions, printed as internal variables
  for (const auto& pair : pads_ ? livehd::graph_util::release_pairs(*graph) : std::vector<livehd::graph_util::Release_pair>{}) {
    pad_hidden.insert(pair.drive);
    if (!pair.input) {
      (pair.pad.empty() ? pad_outputs : pad_inouts).insert(pair.value);
      pad_hidden.insert(pair.pad);
    }
  }
  bool first_arg = true;
  for (const auto& [decl, is_input] : gio->decls_in_port_order()) {
    if (pad_hidden.contains(decl->name)) {
      declared_name_counts.insert({get_scaped_name(decl->name), 1});
      continue;  // declare_pads
    }
    note_module(fout);
    if (!first_arg) {
      fout->append("  ,");
    } else {
      fout->append("   ");
    }
    first_arg = false;

    const auto name = get_scaped_name(decl->name);
    // A port OWNS its spelling: reserve it before anything else can be handed
    // the same one. Instance names in particular are source-derived now (the
    // LHS variable of the call), and `out = add(…)` on a module whose output is
    // `out` would otherwise emit `add out(…)` beside `output reg out` — an
    // illegal redefinition rather than a de-collided `out_cgen1`.
    declared_name_counts.insert({name, 1});

    // Prefer the concrete HHDS pin width when present. Some imported GraphIO
    // declarations can retain stale placeholder widths, while the graph pin
    // has already been fixed by bitwidth propagation.
    hhds::Pin_class pin = is_input ? graph->get_input_pin(decl->name) : graph->get_output_pin(decl->name);
    const auto bits = pin.is_invalid() ? decl->bits : livehd::graph_util::bits_of(pin, *gio, decl->name);

    // GraphIO is the source-language port contract. LGraph's internal values
    // are signed unbounded integers and an unsigned port is a non-negative
    // range, so preserve the declared Verilog sign at this physical boundary
    // instead of inserting a Get_mask node into the graph.
    if (is_input) {
      fout->append(structural_wiring_ || decl->unsign ? "input " : "input signed ");
    } else if (pad_outputs.contains(decl->name)) {
      fout->append(structural_wiring_ || decl->unsign ? "output " : "output signed ");
    } else if (pad_inouts.contains(decl->name)) {
      fout->append(structural_wiring_ || decl->unsign ? "inout " : "inout signed ");
    } else {
      fout->append(structural_wiring_ ? "output " : decl->unsign ? "output reg " : "output reg signed ");
    }

    if (bits > 1) {
      fout->append("[", std::to_string(bits - 1), ":0] ", name, "\n");
    } else {
      fout->append(name, "\n");
    }

    // Map the corresponding HHDS pin (driver for inputs, sink for outputs) into pin2var.
    if (!pin.is_invalid()) {
      pin2var.emplace(pin.get_class_index(), name);
      if (bits > 0) {
        io_decl_bits_[pin.get_class_index()] = bits;
      }
      if (decl->unsign) {
        pin2var_unsigned_.insert(pin.get_class_index());
      }
    }
  }

  note_module(fout);
  fout->append(");\n");
  if (!pad_hidden.empty()) {
    declare_pads(fout, graph);
  }
}

void Cgen_verilog::create_memories(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  for (auto node : graph->body().nodes()) {
    if (type_op_of(node) != Ntype_op::Memory) {
      continue;
    }
    process_memory(fout, node);
  }
}

void Cgen_verilog::create_subs(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  // Icarus runs always_comb at time zero before its driver may have run.
  // It lacks deferred immediate assertions. Sample after the active queue
  // settles. At startup even #0 precedes its first always_comb sweep, so
  // a local NBA schedules that first sample. This also checks constants
  // and preserves failures for a condition that stays unknown.
  auto runtime_check = [&](const auto& cond, const std::string& check) {
    fout->append(R"(// synthesis translate_off
`ifdef __ICARUS__
initial begin
  begin
    reg started;
    started <= 1;
    @(posedge started);
  end
  forever begin
    #0;
`else
always_comb begin
`endif
)");
    fout->append("  ", check, "\n");
    fout->append("`ifdef __ICARUS__\n    @(", get_wire_or_const(cond), ");\n  end\n`endif\nend\n");
    fout->append("// synthesis translate_on\n");
  };
  for (auto node : graph->body().nodes()) {
    if (!is_type_sub(node)) {
      continue;
    }

    auto sub_io = node.get_subnode_io();
    if (!sub_io) {
      continue;
    }

    // A sim.warn_undefined marker: the emitted Verilog already has the X read /
    // dropped write it reports on, so there is nothing to write.
    if (sub_io->get_name() == livehd::graph_util::lgundef_module_name) {
      continue;
    }

    // Runtime range-select guard (`a#[lo..=hi]`): an `lgassert` Sub is a
    // recognized primitive, NOT a real sub-graph. Lower it to an inline
    // SystemVerilog immediate assertion on its `cond` input. It drives no data
    // output, so the equivalence check (which compares module outputs) is
    // unaffected; the instance-name attr carries the file:line for the message.
    // Wrapped in `synthesis translate_off`/`on` so synthesis + the yosys LEC
    // reader skip the simulation-only `assert … else $error` action block
    // (yosys cannot parse the `else`), while RTL simulators keep it live.
    if (sub_io->get_name() == livehd::graph_util::lgassert_module_name) {
      auto cond = get_driver(find_sink_pin(node, "cond"));
      if (cond.is_invalid()) {
        continue;
      }
      // The instance-name attr is the whole message (tolg names the check:
      // a descending range select, an out-of-range array index).
      std::string loc;
      if (auto nm = node.attr(hhds::attrs::name); nm.has()) {
        loc = std::string{nm.get()};
      }
      note_src(fout, node);
      runtime_check(cond, absl::StrCat("assert (", get_wire_or_const(cond),
                                       ") else $error(\"lgassert: ", loc.empty() ? std::string{"runtime check failed"} : loc, "\");"));
      continue;
    }

    // User property materialized by pass.formal/tolg (`fproperty`): a recognized
    // primitive carrying a 1-bit cond and a packed "<kind>\x1f<loc>\x1f<msg>" name
    // attr. Skip emission when pass.formal proved it (no runtime check needed);
    // otherwise emit an immediate assert/assume in synthesis-off (LEC-invisible).
    if (sub_io->get_name() == livehd::graph_util::fproperty_module_name) {
      // A DEFERRED obligation outranks a `proven` stamp. pass.formal marks a
      // selected-top IO assume BOTH proven (the only channel that keeps it an
      // active hypothesis for verify/LEC) and runtime_check (its verdict was
      // never Proven, so the netlist must still police the environment). Only a
      // genuinely discharged obligation — proven with NO deferred check — is
      // elided here.
      if (!livehd::graph_util::has_runtime_check(node) && livehd::graph_util::proven_of(node) != 0) {
        continue;  // pass.formal discharged it -> elide the runtime check
      }
      auto cond = get_driver(find_sink_pin(node, "cond"));
      if (cond.is_invalid()) {
        continue;
      }
      std::string kind = "assert";
      std::string loc;
      std::string msg;
      if (auto nm = node.attr(hhds::attrs::name); nm.has()) {
        std::string packed{nm.get()};
        if (auto p1 = packed.find('\x1f'); p1 != std::string::npos) {
          kind = packed.substr(0, p1);
          auto p2 = packed.find('\x1f', p1 + 1);
          if (p2 == std::string::npos) {
            loc = packed.substr(p1 + 1);
          } else {
            loc = packed.substr(p1 + 1, p2 - p1 - 1);
            msg = packed.substr(p2 + 1);
          }
        }
      }
      // Sanitize the user message for a Verilog string literal.
      for (auto& ch : msg) {
        if (ch == '"' || ch == '\\' || ch == '\n' || ch == '\r') {
          ch = ' ';
        }
      }
      std::string detail = kind;
      if (!loc.empty()) {
        detail += absl::StrCat(" at ", loc);
      }
      if (!msg.empty()) {
        detail += absl::StrCat(": ", msg);
      }
      note_src(fout, node);
      if (kind == "assume" || kind == "assume_nocheck") {
        runtime_check(cond, absl::StrCat("assume (", get_wire_or_const(cond), ");"));
      } else {
        runtime_check(cond, absl::StrCat("assert (", get_wire_or_const(cond), ") else $error(\"", detail, "\");"));
      }
      continue;
    }

    // Pins in port_id order for a deterministic instance-connection order. The
    // connections are named (.name(sig)), so this only fixes the textual order.
    const auto ordered = sub_io->decls_in_port_order();

    if (node.is_loop_subnode()) {
      const auto group = node.subnode_group();
      group.validate();

      const auto signed_literal = [](uint32_t bits, int64_t value) {
        bits = std::max<uint32_t>(bits, 1);
        if (value >= 0) {
          return absl::StrCat(bits, "'sd", static_cast<uint64_t>(value));
        }
        const uint64_t magnitude = static_cast<uint64_t>(-(value + 1)) + 1;
        return absl::StrCat("-", bits, "'sd", magnitude);
      };

      for (const auto occurrence : group.occurrences()) {
        const auto bindings = occurrence.input_bindings();

        // Resolve and cache every input before emitting the call. Recurrences
        // refer only to ordinal-1, so a streaming ordinal walk is sufficient.
        for (const auto& input : sub_io->get_input_pin_decls()) {
          const Loop_pin_key input_key{node.get_class_index(), occurrence.ordinal(), input.port_id};
          std::string direct;
          std::string previous_output;
          std::string previous_input;
          bool has_inactive_bypass = false;
          std::vector<std::string> activation_terms;

          for (const auto& binding : bindings) {
            if (binding.input_port() != input.port_id) {
              continue;
            }
            using Kind = hhds::Input_binding_kind;
            switch (binding.kind()) {
              case Kind::invariant_external:
              case Kind::carry_initial     :
              case Kind::external_activation:
                if (!binding.stored_edges().empty()) {
                  direct = get_wire_or_const(binding.stored_edges().front().driver, static_cast<int>(input.bits), sub_io->is_unsign(input.name));
                } else if (binding.kind() == Kind::external_activation) {
                  direct = "1'b1";
                }
                break;
              case Kind::domain_index:
                if (binding.index_value()) {
                  direct = signed_literal(input.bits, *binding.index_value());
                }
                break;
              case Kind::previous_occurrence_output: {
                I(binding.source_port() && binding.source_ordinal());
                const Loop_pin_key source{node.get_class_index(), *binding.source_ordinal(), *binding.source_port()};
                auto it = loop_output_vars_.find(source);
                I(it != loop_output_vars_.end());
                previous_output = it->second;
                break;
              }
              case Kind::previous_occurrence_activation: {
                I(binding.source_port() && binding.source_ordinal());
                const Loop_pin_key source{node.get_class_index(), *binding.source_ordinal(), *binding.source_port()};
                auto it = loop_input_exprs_.find(source);
                I(it != loop_input_exprs_.end());
                activation_terms.push_back(it->second);
                break;
              }
              case Kind::previous_occurrence_next_active: {
                I(binding.source_port() && binding.source_ordinal());
                const Loop_pin_key source{node.get_class_index(), *binding.source_ordinal(), *binding.source_port()};
                auto it = loop_output_vars_.find(source);
                I(it != loop_output_vars_.end());
                activation_terms.push_back(it->second);
                break;
              }
              case Kind::inactive_carry_bypass: {
                I(binding.source_port() && binding.source_ordinal());
                const Loop_pin_key source{node.get_class_index(), *binding.source_ordinal(), *binding.source_port()};
                auto it = loop_input_exprs_.find(source);
                I(it != loop_input_exprs_.end());
                previous_input = it->second;
                has_inactive_bypass = true;
                break;
              }
            }
          }

          std::string expression = direct;
          bool composed = false;  // a NEW composite over other cached entries
          if (has_inactive_bypass) {
            const auto desc = group.loop();
            I(desc && desc->activation_input && occurrence.ordinal() > 0);
            const Loop_pin_key active_key{node.get_class_index(), occurrence.ordinal() - 1, *desc->activation_input};
            auto active_it = loop_input_exprs_.find(active_key);
            I(active_it != loop_input_exprs_.end() && !previous_output.empty() && !previous_input.empty());
            expression = absl::StrCat("(", active_it->second, " ? ", previous_output, " : ", previous_input, ")");
            composed = true;
          } else if (!activation_terms.empty()) {
            expression = activation_terms.front();
            for (size_t i = 1; i < activation_terms.size(); ++i) {
              expression = absl::StrCat("(", expression, " && ", activation_terms[i], ")");
              composed = true;
            }
          } else if (!previous_output.empty()) {
            expression = previous_output;
          }
          // A composite is built from the PREVIOUS ordinal's cached entry, so
          // caching its TEXT nests one level per occurrence: activation and
          // inactive-carry expressions grow O(ordinal) each and are re-pasted at
          // every instantiation, which turns a 256-iteration loop into a
          // multi-hundred-megabyte .v. Bind it to a real net instead and cache
          // the NAME, exactly as loop_output_vars_ already does for the output
          // half. Declared here, immediately ahead of the instance that reads it.
          if (composed) {
            auto* lib = group.target_io().get_library();
            I(lib != nullptr);
            auto base = hhds::format_occurrence_path(*lib, occurrence.path());
            if (base.empty()) {
              base = absl::StrCat("u_", sub_io->get_name(), "__li", occurrence.ordinal());
            }
            auto wire_name = get_unique_decl_name(get_scaped_name(absl::StrCat(unquote_prp_name(base), "_i", input.port_id)));
            const uint32_t bits = std::max<uint32_t>(input.bits, 1);
            if (bits <= 1) {
              fout->append("wire signed ", wire_name, ";\n");
            } else {
              fout->append("wire signed [", std::to_string(bits - 1), ":0] ", wire_name, ";\n");
            }
            fout->append("assign ", wire_name, " = ", expression, ";\n");
            expression = std::move(wire_name);
          }
          if (!expression.empty()) {
            loop_input_exprs_.insert_or_assign(input_key, std::move(expression));
          }
        }

        note_src(fout, node);
        fout->append(get_scaped_name(flat_module_name(sub_io->get_name())), " ", loop_instance_name(node, occurrence), "(\n");
        bool first_entry = true;
        for (const auto& io : ordered) {
          std::string signal;
          const Loop_pin_key key{node.get_class_index(), occurrence.ordinal(), io.decl->port_id};
          if (io.is_input) {
            if (auto it = loop_input_exprs_.find(key); it != loop_input_exprs_.end()) {
              signal = it->second;
            }
          } else if (auto it = loop_output_vars_.find(key); it != loop_output_vars_.end()) {
            signal = it->second;
          }
          if (signal.empty()) {
            continue;
          }
          fout->append(absl::StrCat(first_entry ? "" : ",", ".", get_scaped_name(io.decl->name), "(", signal, ")\n"));
          first_entry = false;
        }
        note_src(fout, node);
        fout->append(");\n");
      }
      continue;
    }

    auto iname = sub_instance_name(node);

    note_src(fout, node);
    fout->append(get_scaped_name(flat_module_name(sub_io->get_name())), " ", iname, "(\n");

    bool first_entry = true;

    // Connections come from the instance's existing edges: a declared port with
    // no materialized pin (unused output, unconnected input) has no edge, and
    // probing it via get_driver_pin/get_sink_pin asserts inside hhds find_pin.
    absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> in_conn;   // sink port_id -> its driver
    absl::flat_hash_map<hhds::Port_id, hhds::Pin_class> out_conn;  // driver port_id -> consumed driver pin
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      in_conn.emplace(sink.get_port_id(), drv);
    }
    for (const auto& odrv : node.out_sorted_pins()) {
      out_conn.emplace(odrv.get_port_id(), odrv);
    }

    for (const auto& io : ordered) {
      hhds::Pin_class dpin;
      const auto& conn = io.is_input ? in_conn : out_conn;
      if (auto it = conn.find(io.decl->port_id); it != conn.end()) {
        dpin = it->second;
      }
      if (!dpin.is_invalid()) {
        note_src(fout, node);
        // The port name must be escaped like the callee's own port DECLARATION
        // (get_scaped_name): a tuple-typed port flattens to a dotted leaf name
        // (`req.a`), which is only legal Verilog as `.\req.a (...)`.
        int input_width = static_cast<int>(io.decl->bits);
        if (structural_wiring_ && io.is_input && sub_io->has_graph()) {
          const auto target = sub_io->get_graph();
          const auto port = target->get_input_pin(io.decl->name);
          if (!port.is_invalid()) {
            input_width = livehd::graph_util::bits_of(port, *sub_io, io.decl->name);
          }
        }
        fout->append(absl::StrCat(first_entry ? "" : ",", ".", get_scaped_name(io.decl->name), "(",
                                  structural_wiring_ && io.is_input ? structural_range(dpin, input_width, 0, true)
                                  : io.is_input                     ? get_wire_or_const(dpin, static_cast<int>(io.decl->bits), sub_io->is_unsign(io.decl->name))
                                                                    : get_wire_or_const(dpin),
                                  ")\n"));
        first_entry = false;
      }
    }

    note_src(fout, node);
    fout->append(");\n");
  }
}

void Cgen_verilog::create_clock_cells(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  for (auto node : graph->body().nodes()) {
    if (type_op_of(node) != Ntype_op::Clock_cell || !node.has_out_edges()) {
      continue;
    }
    auto clk = get_driver(find_sink_pin(node, "clk_ref"));
    if (clk.is_invalid()) {
      livehd::diag::err("inou.cgen", "clock-cell-missing-clock", "internal").msg("Clock_cell `{}` has no clk_ref", debug_name(node)).fatal();
      return;
    }

    int64_t div = 1;
    if (auto d = get_driver(find_sink_pin(node, "div")); !d.is_invalid()) {
      if (!d.is_const() || !const_of(d).is_just_i64()) {
        livehd::diag::err("inou.cgen", "clock-cell-div", "unsupported").msg("Clock_cell `{}` has a non-constant divider", debug_name(node)).fatal();
        return;
      }
      div = const_of(d).to_just_i64();
    }
    if (div != 1) {
      livehd::diag::err("inou.cgen", "clock-cell-div", "unsupported")
          .msg("Clock_cell `{}` requests div={}, but Verilog lowering supports only div=1", debug_name(node), div)
          .fatal();
      return;
    }

    bool invert = false;
    if (auto d = get_driver(find_sink_pin(node, "invert")); !d.is_invalid()) {
      if (!d.is_const()) {
        livehd::diag::err("inou.cgen", "clock-cell-invert", "unsupported").msg("Clock_cell `{}` has a non-constant invert flavour", debug_name(node)).fatal();
        return;
      }
      invert = !const_of(d).is_known_false();
    }

    const auto dpin = node.get_driver_pin(0);
    // Optional gates reappear as an unknown data arm at each receiving
    // flop. Only the required term belongs on the emitted clock. Other
    // sinks would not get that arm, so refuse them here.
    if (!get_driver(find_sink_pin(node, "clock_gate_optional_enable")).is_invalid()) {
      for (const auto& edge : dpin.out_edges()) {
        if (invert || is_graph_output_pin(edge.sink) || type_op_of(edge.sink.get_master_node()) != Ntype_op::Flop
            || edge.sink.get_port_id() != Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")) {
          livehd::diag::err("inou.cgen", "optional-clock-sink", "unsupported")
              .msg("Optional clock gate `{}` requires plain positive-edge flop sinks", debug_name(node))
              .fatal();
          return;
        }
      }
    }
    auto oit = pin2var.find(dpin.get_class_index());
    auto lit = clock_latch_vars_.find(node.get_class_index());
    I(oit != pin2var.end() && lit != clock_latch_vars_.end());
    const auto clk_expr = get_expression(clk);
    const auto en_pin = get_driver(find_sink_pin(node, "en"));
    const auto en_expr = en_pin.is_invalid() ? std::string{"1'b1"} : get_expression(en_pin);

    note_src(fout, node);
    if ((en_pin.is_invalid() || en_pin.is_known_true()) && !get_driver(find_sink_pin(node, "clock_gate_optional_enable")).is_invalid()) {
      fout->append(absl::StrCat("assign ", oit->second, " = ", clk_expr, ";\n"));
      continue;
    }
    fout->append("always_latch begin\n");
    fout->append(absl::StrCat("  if (", invert ? "" : "!", clk_expr, ") ", lit->second, " <= ", en_expr, ";\n"));
    fout->append("end\n");
    if (invert) {
      fout->append(absl::StrCat("assign ", oit->second, " = ", clk_expr, " | ~", lit->second, ";\n"));
    } else {
      fout->append(absl::StrCat("assign ", oit->second, " = ", clk_expr, " & ", lit->second, ";\n"));
    }
  }
}

void Cgen_verilog::create_combinational(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  // The block below is a SEQUENCE of blocking assignments, so its statement
  // order has to be topological. `hhds::Node_order::forward` supplies that only
  // while the graph is acyclic under the BACKEND's model, and a false comb loop
  // through a pure-comb instance is a LIVE cycle for it: `Graph::set_subnode`
  // re-stamps such an instance to a non-`loop_break` type, so the whole SCC ends
  // up in that iterator's raw-index tail, emitted with no dependency check.
  //
  // cgen must NOT repair the graph to make its own schedule work (it used to
  // dissolve the instance here). Instead: when a cycle exists, take a read-only
  // order of our own and CLOSE the block at each instance that order had to cut,
  // so the surviving dependency crosses a process boundary -- an ordinary
  // inter-process edge the simulator schedules -- rather than sitting
  // mis-ordered inside one block, which is the form that ships wrong values.
  //
  // Bound each process at cell boundaries. Yosys proc_clean erases assignments
  // from a vector one at a time, making a single huge wiring process quadratic.
  // Cells retain their blocking-assignment sequence; dependencies between cells
  // cross ordinary combinational process boundaries.
  absl::flat_hash_set<hhds::Node_class> cyc;
  livehd::graph_util::word_level_cycle_nodes(graph, /*strict=*/true, cyc);

  std::vector<hhds::Node_class> order;
  absl::flat_hash_set<hhds::Node_class> cut_subs;
  bool split_blocks = true;
  if (!cyc.empty()) {
    std::vector<hhds::Node_class> residual;
    livehd::graph_util::comb_emit_order(graph, order, &cut_subs, &residual);
    if (!residual.empty()) {
      split_blocks = false;
      livehd::diag::warn("inou.cgen.verilog", "combinational-loop", "internal")
          .msg(
              "'{}': {} node(s) on a combinational cycle with no instance to break it -- they are emitted in raw "
              "storage order at the tail of the always_comb, so one of them reads a variable before the line that "
              "assigns it",
              graph->get_name(), residual.size())
          .hint(
              "a genuine per-bit self dependency (e.g. `w = w + 1`), or a packed self-reference lnast.tolg could "
              "not split -- run with LHD_SIM_SPLIT_DEBUG=1")
          .emit();
    }
  }

  bool block_open = false;
  size_t block_cells = 0;
  const auto open_block = [&]() {
    if (!block_open) {
      note_module(fout);
      fout->append("always_comb begin\n");
      block_open = true;
    }
  };
  const auto close_block = [&]() {
    if (block_open) {
      note_module(fout);
      fout->append("end\n");
      block_open = false;
      block_cells = 0;
    }
  };

  // create_locals aliases a Set_mask chain onto one procedural accumulator.
  // Keep its entire write lifetime in one block, including intervening cells
  // that compute a later slice's value. Looking only at the upcoming target
  // lets such an intervening read split the accumulator's later writes into
  // another always_comb driver.
  absl::flat_hash_map<std::string, size_t> remaining_writes;
  for (auto node : graph->body().nodes()) {
    const auto op = type_op_of(node);
    if (op == Ntype_op::Clock_cell || Ntype::has_multiple_driver_pins(op) || !node.has_out_edges() || is_type_register(node)) {
      continue;
    }
    if (auto it = pin2var.find(node.get_driver_pin(0).get_class_index()); it != pin2var.end()) {
      ++remaining_writes[it->second];
    }
  }
  absl::flat_hash_set<std::string> pending_targets;

  const auto emit_one = [&](const hhds::Node_class& node) {
    auto op = type_op_of(node);
    if (op == Ntype_op::Clock_cell) {
      return;  // emitted as a latch + continuous assignment below
    }
    if (Ntype::has_multiple_driver_pins(op)) {
      return;
    }
    // is_type_register excludes Flop/Fflop/Latch/Memory from combinational
    // expression emission (Memory is already handled by has_multiple_driver_pins above);
    // a Latch is emitted as a level-sensitive block in create_registers.
    if (!node.has_out_edges() || is_type_register(node)) {
      return;
    }
    if (bits_of(node.get_driver_pin(0)) == 0) {
      if (op != Ntype_op::AttrSet && op != Ntype_op::Mux && op != Ntype_op::Hotmux) {
        // missing bits; was a hard error in the original — skip silent.
      }
    }
    std::string target;  // the procedural variable this cell assigns, if any
    if (auto it = pin2var.find(node.get_driver_pin(0).get_class_index()); it != pin2var.end()) {
      target = it->second;
    }
    // `>=`, not `==`: a deferred split must still be taken at the next safe
    // cell rather than being skipped for the rest of the def.
    if (split_blocks && block_cells >= 256 && pending_targets.empty()) {
      close_block();
    }
    open_block();
    if (op == Ntype_op::Mux) {
      process_mux(fout, node);
    } else if (op == Ntype_op::Hotmux) {
      process_hotmux(fout, node);
    } else {
      process_simple_node(fout, node);
    }
    if (!target.empty()) {
      auto it = remaining_writes.find(target);
      if (it != remaining_writes.end() && --it->second != 0) {
        pending_targets.insert(target);
      } else {
        pending_targets.erase(target);
      }
    }
    ++block_cells;
  };

  if (cyc.empty()) {
    open_block();  // an empty always_comb is still emitted, exactly as before
    for (auto node : graph->body().nodes(hhds::Node_order::forward)) {
      emit_one(node);
    }
  } else {
    for (const auto& node : order) {
      if (type_op_of(node) == Ntype_op::Sub) {
        if (cut_subs.contains(node)) {
          close_block();  // the instance is a concurrent module item: emitting
                          // it stays create_subs' job, but the dependency that
                          // runs THROUGH it must not stay inside one block
        }
        continue;
      }
      emit_one(node);
    }
  }

  close_block();
}

void Cgen_verilog::create_outputs(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  note_module(fout);
  fout->append("always_comb begin\n");
  size_t block_cells = 0;
  const auto next_cell = [&]() {
    if (block_cells == 256) {
      note_module(fout);
      fout->append("end\nalways_comb begin\n");
      block_cells = 0;
    }
    ++block_cells;
  };
  auto gio = graph->get_io();
  I(gio);
  for (const auto& d : gio->get_output_pin_decls()) {
    auto spin = graph->get_output_pin(d.name);
    if (spin.is_invalid()) {
      continue;
    }
    auto out_dpin = get_driver(spin);
    if (out_dpin.is_invalid()) {
      continue;
    }
    const auto name = pin2var.at(spin.get_class_index());  // the port, or its variable (declare_pads)
    auto expr = get_expression(out_dpin);
    if (name != expr) {
      next_cell();
      // An inlined expression's statement line lands here — anchor
      // the output assignment at its driver cell's source.
      note_src(fout, out_dpin.get_master_node());
      fout->append("  ", name, " = ", expr, ";\n");
    }
  }
  for (auto node : graph->body().nodes()) {
    if (is_type_flop(node)) {
      next_cell();
      process_flop(fout, node);
    }
  }
  note_module(fout);
  fout->append("end\n");
}

void Cgen_verilog::create_registers(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  for (auto node : graph->body().nodes()) {
    if (type_op_of(node) == Ntype_op::Latch) {
      process_latch(fout, node);
      continue;
    }
    if (!is_type_flop(node)) {
      continue;
    }

    auto dpin = node.get_driver_pin(0);
    std::string name = get_wire_or_const(dpin);
    const auto name_next = get_append_to_name(name, "___next_");

    std::string edge = "posedge";
    auto posclk_sink = find_sink_pin(node, "posclk");
    auto posclk_dpin = get_driver(posclk_sink);
    // `posclk` is a comptime pin: probe it, never assume. A non-constant driver
    // is not "false" -- reading it as one used to silently emit `negedge`, and
    // const_of() on it is a hard abort.
    if (posclk_dpin.is_known_false()) {
      edge = "negedge";
    }
    auto clock_sink = find_sink_pin(node, "clock_pin");
    // Use get_expression (not pin_wire_name directly): an internal/derived clock
    // (a gated/buffered clock feeding the flop's clock_pin) may be either a
    // DECLARED net — e.g. a `Get_mask` masking `clk & en` to 1 bit, whose wire
    // name carries cgen's `_u` suffix recorded in pin2var (pin_wire_name returns
    // the bare name, so `always @(posedge get_mask_16)` would miss the real
    // `get_mask_16_u` net) — or a plain module-input clock, which falls through
    // to its input name.
    //
    // What it must NEVER return here is an INLINE EXPRESSION. It used to: a
    // single-fanout derived clock (`clk_b & gate` read only by this clock_pin)
    // was left undeclared and emitted as `always @(posedge (clk_b & gate))`,
    // which is legal Verilog that our own reader rejects (`unsupported-clock`,
    // "the clock must be a plain signal") — cgen output LiveHD could not read
    // back, and tests/equiv/mclk_derived failed on exactly that. create_locals'
    // THIRD pass now force-declares every clock_pin driver, so the pin is in
    // pin2var by the time we get here and get_expression yields a net name.
    const auto clock_driver = get_driver(clock_sink);
    std::string clock = get_expression(clock_driver);

    std::string reset_async;
    std::string reset;
    bool negreset = false;

    auto reset_sink = find_sink_pin(node, "reset_pin");
    auto reset_dpin = get_driver(reset_sink);
    if (!reset_dpin.is_invalid()) {
      if (reset_dpin.is_const()) {
        // A constant reset is a LEVEL like any other: `negreset` applies (a specialized active-low
        // reset tied high never fires). pass.cprop folds known ones away; this keeps a graph that
        // skipped compile (an lg: input) honest. A known level is spelled `1'b1` or dropped.
        const auto& reset_const = const_of(reset_dpin);
        const bool nonzero = !reset_const.is_known_false() && !reset_const.same_repr(*Dlop::from_string("false"));
        bool neg = false;
        if (auto negreset_dpin = get_driver(find_sink_pin(node, "negreset")); negreset_dpin.is_const()) {
          neg = !const_of(negreset_dpin).is_known_false();
        }
        if (reset_const.has_unknowns()) {
          if (nonzero) {
            reset = const_to_verilog(reset_const);
            negreset = neg;
          }
        } else if (nonzero != neg) {
          reset = "1'b1";
        }
      } else {
        reset = get_wire_or_const(reset_dpin);

        // A reset is a 1-bit boolean: its level test and (especially) any async
        // edge event must be on a single bit. A DERIVED reset driver (e.g. a
        // scan-bypass mux `scanmode ? scan_reset_n : rst_ni`) can carry an
        // inferred-wider width whose upper bits are always 0; yosys rejects a
        // posedge/negedge event on a multi-bit net. Narrow to bit 0 (exact for
        // a boolean reset, and consistent between the edge and the level test).
        if (bits_of(reset_dpin) > 1) {
          reset = absl::StrCat(reset, "[0]");
        }

        // Both are comptime flavour pins: probe, never assume (see `posclk`).
        auto negreset_dpin = get_driver(find_sink_pin(node, "negreset"));
        if (negreset_dpin.is_const()) {
          negreset = !const_of(negreset_dpin).is_known_false();
        }
        auto async_dpin = get_driver(find_sink_pin(node, "async"));
        if (async_dpin.is_const() && !const_of(async_dpin).is_known_false()) {
          reset_async = absl::StrCat(negreset ? " or negedge " : " or posedge ", reset);
        }
      }
    }

    std::string reset_initial = "'h0";
    auto initial_dpin = get_driver(find_sink_pin(node, "initial"));
    if (!initial_dpin.is_invalid()) {
      // Value context: use get_expression (not get_wire_or_const) so a computed,
      // single-fanout reset/initial driver that was inlined into pin2expr is
      // emitted inline. get_wire_or_const ignores pin2expr and would return a
      // bare, undriven wire name (X). Matches how the flop's din is referenced.
      reset_initial = get_expression(initial_dpin);
    }

    // Pipeline depth: the pipe_min/pipe_max comptime pins make one
    // Flop cell model a whole depth-d shift register. Unset pins => depth 1
    // (today's single flop, bit-for-bit). For a ranged depth (min<max) the
    // realization default at Verilog emission is the declared MINIMUM (the
    // LG pass2 knob picks differently later); pipe_max is for the checker
    // and the slop simulation, never read here.
    int64_t depth = 1;
    {
      auto pm_dpin = get_driver(find_sink_pin(node, "pipe_min"));
      if (pm_dpin.is_const()) {
        depth = const_of(pm_dpin).to_just_i64();
      }
    }

    // Write-enable: a conditionally-written state register holds
    // its value when the OR-of-write-conditions is false (no din=q feedback
    // mux is ever inserted — the enable IS the hold).
    std::string enable;
    {
      auto enable_dpin = get_driver(find_sink_pin(node, "enable"));
      if (!enable_dpin.is_invalid() && !enable_dpin.is_const()) {
        // VALUE context: get_expression, not get_wire_or_const — the same fix
        // M1 had to make for the latch's din/enable and this block's clock_pin.
        // A COMPUTED, single-fanout enable driver is inlined into pin2expr and
        // never declared as a wire, so get_wire_or_const returns a bare
        // undeclared name and the emitted `if (and_80)` does not elaborate
        // (iverilog: "Unable to bind wire/reg/memory"; yosys silently invents an
        // implicit wire reading X, which is worse). Previously unreachable
        // because every emitter gave a flop enable fanout >= 2; pass.single_edge
        // synthesizes `enable & (phase == slot)` with exactly one consumer.
        enable = get_expression(enable_dpin);
      } else if (!enable_dpin.is_invalid() && enable_dpin.is_known_false()) {
        // A constant-false enable never loads; dropping it as "no enable"
        // wrote din on every edge (cprop folds the depth-1 case to din = q).
        enable = "1'b0";
      }
    }

    // Anchor the whole always block at the reg's source site.
    note_src(fout, node);

    // A resetless constant initial pin specifies power-on contents, as it does
    // for a Memory before memory lowering. A reset-backed initial pin remains
    // only its reset value and must not invent a power-on guarantee.
    const bool power_on_init = reset.empty() && initial_dpin.is_const();
    if (power_on_init) {
      fout->append("initial ", name, " = ", reset_initial, ";\n");
    }

    std::string data = name_next;
    if (!clock_driver.is_invalid() && !clock_driver.is_const() && !is_graph_input_pin(clock_driver)
        && type_op_of(clock_driver.get_master_node()) == Ntype_op::Clock_cell) {
      const auto optional = get_driver(find_sink_pin(clock_driver.get_master_node(), "clock_gate_optional_enable"));
      if (!optional.is_invalid()) {
        if (depth > 1 || edge != "posedge") {
          livehd::diag::err("inou.cgen", "optional-clock-flop", "unsupported")
              .msg("Flop `{}` on an optional gate must have one positive-edge stage", debug_name(node))
              .fatal();
          return;
        }
        data = absl::StrCat("(", get_expression(optional), ") ? ", name_next, " : 'x");
      }
    }
    if (depth <= 1) {
      // Depth 1 (or unset): today's single-flop emission, plus the optional
      // enable gate.
      fout->append("always @(", edge, " ", clock, reset_async, " ) begin\n");

      const std::string update
          = enable.empty() ? absl::StrCat(name, " <= ", data, ";\n") : absl::StrCat("if (", enable, ") begin\n", name, " <= ", data, ";\nend\n");
      if (reset.empty()) {
        fout->append(update);
      } else {
        if (negreset) {
          fout->append("if (!", reset, ") begin\n");
        } else {
          fout->append("if (", reset, ") begin\n");
        }
        fout->append(name, " <= ", reset_initial, ";\n");
        fout->append("end else begin\n");
        fout->append(update);
        fout->append("end\n");
      }

      fout->append("end\n");
      continue;
    }

    // depth >= 2: declare the d-1 intermediate stage regs (q itself is the
    // last stage) and emit one clocked block chaining them. Every stage
    // replicates the SAME clock/reset configuration — the inserted-flop
    // contract forbids inventing a different reset style per stage.
    int bits = bits_of(dpin);
    bool out_uns = is_unsign(dpin);
    std::vector<std::string> stage_names;
    stage_names.reserve(static_cast<size_t>(depth) - 1);
    for (int64_t i = 0; i < depth - 1; ++i) {
      auto sname = get_append_to_name(name, absl::StrCat("___pipe", i, "_"));
      if (bits <= 1) {
        fout->append(out_uns ? "reg " : "reg signed ", sname, ";\n");
      } else {
        fout->append(out_uns ? "reg " : "reg signed ", "[", std::to_string(bits - 1), ":0] ", sname, ";\n");
      }
      stage_names.emplace_back(std::move(sname));
    }

    if (power_on_init) {
      for (const auto& sname : stage_names) {
        fout->append("initial ", sname, " = ", reset_initial, ";\n");
      }
    }

    fout->append("always @(", edge, " ", clock, reset_async, " ) begin\n");

    auto emit_chain = [&]() {
      fout->append(stage_names.front(), " <= ", name_next, ";\n");
      for (size_t i = 1; i < stage_names.size(); ++i) {
        fout->append(stage_names[i], " <= ", stage_names[i - 1], ";\n");
      }
      fout->append(name, " <= ", stage_names.back(), ";\n");
    };
    auto emit_enabled = [&]() {
      if (enable.empty()) {
        emit_chain();
      } else {
        fout->append("if (", enable, ") begin\n");
        emit_chain();
        fout->append("end\n");
      }
    };

    if (reset.empty()) {
      emit_enabled();
    } else {
      if (negreset) {
        fout->append("if (!", reset, ") begin\n");
      } else {
        fout->append("if (", reset, ") begin\n");
      }
      for (const auto& sname : stage_names) {
        fout->append(sname, " <= ", reset_initial, ";\n");
      }
      fout->append(name, " <= ", reset_initial, ";\n");
      fout->append("end else begin\n");
      emit_enabled();
      fout->append("end\n");
    }

    fout->append("end\n");
  }
}

void Cgen_verilog::add_to_pin2var(std::shared_ptr<File_output> fout, const hhds::Pin_class& dpin, std::string_view name, bool out_unsigned) {
  if (dpin.is_const()) {
    return;
  }

  if (pin2var.contains(dpin.get_class_index())) {
    return;
  }

  // A simple driver may intentionally use the spelling already owned by the
  // output port it drives.  Detect that before asking for a unique name: the
  // port was pre-reserved, so uniquifying first would turn `q` into `q_cgen1`
  // and defeat the direct-output case below.
  // Structural mode never aliases a port: the node's net has the node's width,
  // and the output loop assigns the port with the explicit extension/truncation.
  std::string output_name;
  if (!structural_wiring_ && !dpin.is_invalid()) {
    for (const auto& e : dpin.out_edges()) {
      if (is_graph_output_pin(e.sink) && get_scaped_name(pin_wire_name(e.sink)) == name) {
        output_name = pin2var.at(e.sink.get_class_index());  // the port, or its variable (declare_pads)
        break;
      }
    }
  }
  const bool redeclares_output = !output_name.empty();
  std::string declared_name = redeclares_output ? output_name : get_unique_decl_name(name);
  pin2var.insert({dpin.get_class_index(), declared_name});
  name = declared_name;

  // Anchor the wire declaration line at its defining cell.
  note_src(fout, dpin.get_master_node());

  int bits = bits_of(dpin);

  std::string reg_str;
  if (out_unsigned) {
    pin2var_unsigned_.insert(dpin.get_class_index());
    reg_str = "reg ";
  } else {
    reg_str = "reg signed ";
  }
  if (structural_wiring_) {
    reg_str = "wire ";
  }

  // A combinational driver that feeds a module output directly is named after
  // that output port, which create_module_io already declared as `output reg
  // <name>`. Emitting a body `reg <name>` here re-declares it (a Verilog
  // compile error). Keep the pin2var mapping (process_mux / consumers resolve
  // the name; an `output reg` is itself readable) but skip the duplicate
  // declaration. (The Sub/Memory output path instead renames to a dedicated
  // net; a simple node keeps the port name and assigns it in place.)
  if (!redeclares_output) {
    if (bits <= 1) {
      fout->append(reg_str, name, ";\n");
    } else {
      fout->append(reg_str, "[", std::to_string(bits - 1), ":0] ", name, ";\n");
    }
  }

  if (!dpin.is_invalid() && is_type_flop(dpin.get_master_node())) {
    auto name_next = get_append_to_name(name, "___next_");
    note_src(fout, dpin.get_master_node());
    if (bits <= 1) {
      fout->append(reg_str, name_next, ";\n");
    } else {
      fout->append(reg_str, "[", std::to_string(bits - 1), ":0] ", name_next, ";\n");
    }
  }
}

void Cgen_verilog::create_locals(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  // A packed update is represented as a linear Set_mask chain.  Giving every
  // link its own full-width reg makes the emitted RTL quadratic in the packed
  // width: Yosys expands each `next = previous` copy bit by bit.  A link whose
  // only reader is the equal-width `a` input of the next Set_mask has no
  // observable intermediate value, so the whole chain can safely update one
  // procedural accumulator in topological order. Unsigned chains may also
  // grow: assigning the original base directly into the final-width carrier
  // performs the same zero extension that each intermediate assignment did.
  // The alias is deliberately limited to an acyclic body.  A body with a
  // word-level cycle is emitted as several always_comb processes, split at
  // instances (create_combinational).  Reusing one accumulator across such a
  // split would give that variable multiple procedural drivers and, worse,
  // lose the old-value copy that carries the already-written packed lanes
  // between processes.
  absl::flat_hash_set<hhds::Node_class> comb_cycle;
  livehd::graph_util::word_level_cycle_nodes(graph, /*strict=*/true, comb_cycle);

  absl::flat_hash_map<pin_key_t, hhds::Pin_class> setmask_next;
  for (auto node : graph->body().nodes()) {
    if (!comb_cycle.empty()) {
      break;
    }
    if (type_op_of(node) != Ntype_op::Set_mask || !node.has_out_edges()) {
      continue;
    }
    const auto dpin = node.get_driver_pin(0);
    hhds::Pin_class only_sink;
    int fanout = 0;
    for (const auto& e : dpin.out_edges()) {
      only_sink = e.sink;
      if (++fanout > 1) {
        break;
      }
    }
    if (fanout != 1) {
      continue;
    }
    const auto next_node = only_sink.get_master_node();
    if (type_op_of(next_node) != Ntype_op::Set_mask || only_sink.get_port_id() != find_sink_pin(next_node, "a").get_port_id()) {
      continue;
    }
    const auto next_dpin = next_node.get_driver_pin(0);
    const auto width = bits_of(dpin);
    const auto next_width = bits_of(next_dpin);
    if (width == next_width || (width < next_width && is_unsign(dpin) && is_unsign(next_dpin))) {
      setmask_next.emplace(dpin.get_class_index(), next_dpin);
    }
  }

  absl::flat_hash_map<pin_key_t, hhds::Pin_class> setmask_terminal;
  for (auto node : graph->body().nodes()) {
    if (type_op_of(node) != Ntype_op::Set_mask) {
      continue;
    }
    auto pin = node.get_driver_pin(0);
    std::vector<hhds::Pin_class> path;
    while (true) {
      if (auto done = setmask_terminal.find(pin.get_class_index()); done != setmask_terminal.end()) {
        pin = done->second;
        break;
      }
      path.emplace_back(pin);
      auto next = setmask_next.find(pin.get_class_index());
      if (next == setmask_next.end()) {
        break;
      }
      pin = next->second;
    }
    for (const auto& member : path) {
      setmask_terminal.insert_or_assign(member.get_class_index(), pin);
    }
  }

  // Clock nets must be claimed before the ordinary traversal: a downstream
  // state/control consumer can otherwise name the Clock_cell output first and
  // add_to_pin2var declares it as a procedural reg, leaving no private enable
  // latch record for the dedicated lowering.
  for (auto node : graph->body().nodes()) {
    if (type_op_of(node) != Ntype_op::Clock_cell || !node.has_out_edges()) {
      continue;
    }
    auto dpin = node.get_driver_pin(0);
    const auto out_name = get_unique_decl_name(get_scaped_name(pin_wire_name(dpin)));
    const auto lat_name = get_unique_decl_name(get_scaped_name(absl::StrCat(out_name, "__en_latched")));
    pin2var.insert_or_assign(dpin.get_class_index(), out_name);
    pin2var_unsigned_.insert(dpin.get_class_index());
    clock_latch_vars_.insert_or_assign(node.get_class_index(), lat_name);
    note_src(fout, node);
    fout->append("wire ", out_name, ";\n");
    fout->append("reg ", lat_name, ";\n");
  }

  for (auto node : graph->body().nodes()) {
    auto op = type_op_of(node);

    if (Ntype::has_multiple_driver_pins(op)) {
      if (op == Ntype_op::Sub || op == Ntype_op::Memory) {
        if (op == Ntype_op::Sub && node.is_loop_subnode()) {
          const auto group = node.subnode_group();
          group.validate();

          // Only parent-body drivers need ordinary local declarations. The
          // descriptor's output->input self-edges are virtualized below and
          // must never create one shared class-level output net.
          //
          // PLURAL reader: a compact loop's carry-IN sink is the one sanctioned
          // two-driver pin in the tree (the seed, plus a self edge from this
          // same instance's carry-out meaning "the previous ordinal"; see
          // pass/legalize's verify_single_driver_sinks). Both drivers must be
          // offered to the `== node` filter below -- that filter is what
          // separates the seed from the self edge. The singular
          // get_driver_pin() hands back only ONE of the two, so when the self
          // edge came first the SEED's declaration was silently skipped, which
          // is the exact failure this comment has always warned about; the
          // migration off inp_edges() to a pin walk is what reintroduced it.
          for (auto e_sink : node.inp_sorted_pins()) {
            for (auto e_drv : e_sink.get_driver_pins()) {
              if (e_drv.get_master_node() == node) {
                continue;
              }
              add_to_pin2var(fout, e_drv, get_scaped_name(pin_wire_name(e_drv)), is_unsign(e_drv));
            }
          }

          // Materialize one private output net per logical call. Declare all
          // interface outputs: a net that has no parent reader can still feed a
          // carry or the next-active recurrence.
          for (const auto occurrence : group.occurrences()) {
            auto* lib = group.target_io().get_library();
            I(lib != nullptr);
            const auto occurrence_name = hhds::format_occurrence_path(*lib, occurrence.path());
            for (const auto& output : group.target_io().get_output_pin_decls()) {
              const Loop_pin_key key{node.get_class_index(), occurrence.ordinal(), output.port_id};
              if (loop_output_vars_.contains(key)) {
                continue;
              }
              auto name = get_unique_decl_name(get_scaped_name(absl::StrCat(occurrence_name, "_o", output.port_id)));
              loop_output_vars_.emplace(key, name);
              // Honor the callee's declared sign, exactly as the ordinary Sub
              // output path below does. A blanket `wire signed` makes every
              // wider read of an unsigned loop output SIGN-extend: a u8 lane
              // holding 8'hC8 widens to 16'hFFC8 while cgen's own expression
              // logic, which reads is_unsign() off the class pin, assumed
              // 16'h00C8.
              const bool out_unsigned = output.unsign;
              if (out_unsigned) {
                loop_output_unsigned_.insert(key);
              }
              if (output.bits <= 1) {
                fout->append(out_unsigned ? "wire " : "wire signed ", name, ";\n");
              } else {
                fout->append(out_unsigned ? "wire [" : "wire signed [", std::to_string(output.bits - 1), ":0] ", name, ";\n");
              }
            }
          }

          // Downstream class edges represent the loop result. Point that class
          // pin at the last logical occurrence without changing graph storage.
          //
          // STAYS ON out_edges(): the filter is per-EDGE (skip the self edge
          // back into this instance), and one driver pin can carry both a self
          // sink and an external one. An out-PIN walk cannot express that.
          if (group.size() != 0) {
            for (const auto& e : node.out_edges()) {
              if (e.sink.get_master_node() == node) {
                continue;
              }
              const Loop_pin_key key{node.get_class_index(), group.size() - 1, e.driver.get_port_id()};
              if (auto it = loop_output_vars_.find(key); it != loop_output_vars_.end()) {
                pin2var.insert_or_assign(e.driver.get_class_index(), it->second);
                // Without this, declared_unsigned_net() is false for the net we
                // just declared `wire` (not `wire signed`), and signed_operand()
                // emits it bare -- the reader would re-sign what the decl
                // deliberately left unsigned.
                if (loop_output_unsigned_.contains(key)) {
                  pin2var_unsigned_.insert(e.driver.get_class_index());
                }
              }
            }
          } else {
            // An empty loop publishes carried initial values directly. Bind
            // the stored class output to the corresponding external input
            // expression; non-carried outputs have no defined reader binding.
            for (const auto& binding : group.zero_count_output_bindings()) {
              if (!binding.source_input_port()) {
                continue;
              }
              hhds::Pin_class initial;
              hhds::Pin_class output;
              // Both walks STAY ON edges: this is the compact-loop carry again
              // (the in-pin one would drop one of the carry-in's two drivers)
              // and the out one filters per-edge on the self sink.
              for (auto e_sink : node.inp_sorted_pins()) {
                auto e_drv = e_sink.get_driver_pin();
                if (e_drv.get_master_node() != node && e_sink.get_port_id() == *binding.source_input_port()) {
                  initial = e_drv;
                  break;
                }
              }
              for (const auto& e : node.out_edges()) {
                if (e.sink.get_master_node() != node && e.driver.get_port_id() == binding.output_port()) {
                  output = e.driver;
                  break;
                }
              }
              if (!initial.is_invalid() && !output.is_invalid()) {
                pin2expr.insert_or_assign(output.get_class_index(), Expr(get_wire_or_const(initial), false));
              }
            }
          }
          continue;
        }

        for (const auto& sink : node.inp_sorted_pins()) {
          const auto drv = sink.get_driver_pin();
          auto name2 = get_scaped_name(pin_wire_name(drv));
          add_to_pin2var(fout, drv, name2, is_unsign(drv));
        }
        if (op == Ntype_op::Memory) {
          // Instance outputs must land on a dedicated net: the dout pin is
          // usually named after the module output it drives (e.g. "q0"), so
          // reusing that name re-declares the port (and an instance output
          // cannot legally drive an `output reg` anyway). create_outputs
          // then emits `q0 = <iname>_dout_<pid>;` like any other driver.
          //
          // Iterate out_sorted_pins() (not the old out_pins()): out_pins()
          // missed driver pid 0 (a zero-write-port ROM's dout) and its handles
          // encoded pins WITHOUT the driver bit, so their class_index never
          // matched a get_driver_pin handle. out_sorted_pins() emits the
          // node-as-pin first and yields canonical driver handles. The
          // re-fetch below is kept so the pin2var key is spelled exactly the
          // way every other writer spells it; pin2var insert dedups repeats.
          //
          // type==2 (array) douts are procedurally assigned in process_memory's
          // always_comb, so they must be `reg`; type 0/1 douts connect to the
          // cgen_memory_* instance ports and must stay nets.
          // Default TRUE: process_memory reads the same pin with `mem_type = 2`
          // as its default, and it now picks procedural (`always_comb`) vs
          // continuous dout assignment from that value. Defaulting the two the
          // other way would emit `always_comb dout = ...` onto a `wire` for a
          // Memory cell that arrives without a `type` pin.
          bool is_array_mem = true;
          for (const auto& tsink : node.inp_sorted_pins()) {
            const auto tdrv = tsink.get_driver_pin();
            if (tsink.get_port_id() == 7 && tdrv.is_const()) {  // pid 7 = "type" (comptime x 1)
              is_array_mem = const_of(tdrv).to_just_i64() == 2;
              break;
            }
          }
          for (const auto& odrv : node.out_sorted_pins()) {
            auto dout = node.get_driver_pin(odrv.get_port_id());
            // Claim the slot FIRST (like the Sub branch below): get_unique_decl_name
            // permanently reserves the name it returns, so computing it for a pin
            // already bound would burn a `_cgenN` counter on a name never declared.
            if (pin2var.contains(dout.get_class_index())) {
              continue;
            }
            // Escape the FULL derived name as one unit: a memory instance name
            // can carry verilog-special chars (e.g. the '.' of a flattened
            // hierarchical name), so escaping iname first and then appending
            // "_dout_N" would drop the suffix past the escaped id's terminating
            // space (`\u_fifo.mem _dout_1`), which yosys cannot parse.
            // De-collide: two same-named Memory instances in one body (flattening,
            // or the occurrences a replica expansion produces) derive the SAME
            // `<iname>_dout_<pid>`, and declaring it twice is an illegal
            // re-declaration. reserve_instance_names only pre-seeds the bare
            // instance name, not these derivatives.
            auto name2 = get_unique_decl_name(get_scaped_name(absl::StrCat(unquote_prp_name(default_instance_name(node)), "_dout_", odrv.get_port_id())));
            pin2var.insert({dout.get_class_index(), name2});
            {
              int bits2 = bits_of(dout);
              // The whole-array read output (Ntype::Memory_readall_pid) carries the
              // ENTIRE array -- size*bits, entry 0 in the low bits -- not one entry.
              // bits_of() on that pin is the ELEMENT width, so declaring from it
              // truncated the {data[size-1],...,data[0]} concat that process_memory
              // drives down to entry 0, and every consumer of the bus (a whole-array
              // `d = q` copy, then the per-entry update) then read garbage. LEC
              // refuted comb_array_const_index_read on exactly this.
              if (static_cast<hhds::Port_id>(odrv.get_port_id()) == Ntype::Memory_readall_pid) {
                int64_t mb = 0;
                int64_t ms = 0;
                for (const auto& msink : node.inp_sorted_pins()) {
                  const auto mdrv = msink.get_driver_pin();
                  if (!mdrv.is_const()) {
                    continue;
                  }
                  auto nm = Ntype::get_sink_name(Ntype_op::Memory, msink.get_port_id());
                  if (nm == "bits") {
                    mb = const_of(mdrv).to_just_i64();
                  } else if (nm == "size") {
                    ms = const_of(mdrv).to_just_i64();
                  }
                }
                if (mb > 0 && ms > 0) {
                  bits2 = static_cast<int>(mb * ms);
                }
              }
              // Follow the dout pin's sign, exactly like the Sub-output net
              // below. upass.tolg stamps every memory read `set_unsign` unless
              // the element type is signed, and it no longer wraps the read in
              // a to_positive Get_mask, so a `signed` net here would make
              // Verilog sign-extend unsigned memory data (`mem[i] + 1` with
              // 8'hff came out 0 instead of 256).
              const bool dout_unsigned = is_unsign(dout);
              if (dout_unsigned) {
                pin2var_unsigned_.insert(dout.get_class_index());
              }
              const char* dout_decl = is_array_mem ? (dout_unsigned ? "reg " : "reg signed ") : (dout_unsigned ? "wire " : "wire signed ");
              if (structural_wiring_) {
                dout_decl = "wire ";
              }
              if (bits2 <= 1) {
                fout->append(dout_decl, name2, ";\n");
              } else {
                fout->append(dout_decl, "[", std::to_string(bits2 - 1), ":0] ", name2, ";\n");
              }
            }
          }
          continue;
        }
        absl::flat_hash_set<hhds::Port_id> declared_sub_outputs;
        for (const auto& odrv : node.out_sorted_pins()) {
          const auto pid = odrv.get_port_id();
          if (!declared_sub_outputs.insert(pid).second) {
            continue;
          }
          // out_sorted_pins(), NOT the old out_pins(): it emits the node-as-pin
          // (driver pid 0) as its first element and hands back CANONICAL driver
          // handles (driver bit set), so this keys pin2var identically to the
          // driver a consumer's in-pin walk sees. out_pins() did neither, and a
          // missed pid-0 driver left the instance connection to create an
          // implicit one-bit Verilog wire and silently truncate the whole Sub
          // output. The pid dedup below is now redundant (one pin per pid) but
          // costs nothing and keeps the loop honest about its own key.
          auto cdpin = node.get_driver_pin(pid);
          // Use a DEDICATED net name (like the Memory dout above), never the wire
          // name: a Sub output that drives a module output directly is otherwise
          // named after that port, and declaring it here re-declares the port
          // (illegal — `Incompatible re-declaration of wire`; also an instance
          // output cannot legally drive an `output reg`). create_outputs then
          // emits `<port> = <iname>_o<pid>;` like any other driver.
          // De-collide: `default_instance_name` is the instance's NAME when it
          // has one, so two same-named instances (a generate loop, or the
          // occurrences produced by expanding a compact loop) would otherwise
          // declare and drive one shared net per port instead of one each.
          // Claim the slot FIRST: get_unique_decl_name permanently reserves the
          // name it hands back, so computing it for a pin another site already
          // bound would burn a `_cgenN` counter on a name never declared.
          if (!pin2var.contains(cdpin.get_class_index())) {
            auto name2 = get_unique_decl_name(get_scaped_name(absl::StrCat(unquote_prp_name(default_instance_name(node)), "_o", pid)));
            pin2var.insert({cdpin.get_class_index(), name2});
            const bool out_unsigned = is_unsign(cdpin);
            if (out_unsigned) {
              pin2var_unsigned_.insert(cdpin.get_class_index());
            }
            int bits2 = bits_of(cdpin);
            if (bits2 <= 1) {
              fout->append(structural_wiring_ || out_unsigned ? "wire " : "wire signed ", name2, ";\n");
            } else {
              fout->append(structural_wiring_ || out_unsigned ? "wire [" : "wire signed [", std::to_string(bits2 - 1), ":0] ", name2, ";\n");
            }
          }
        }
      }
      continue;
    }
    I(op != Ntype_op::Sub && op != Ntype_op::Memory);

    if (op == Ntype_op::Clock_cell) {
      auto dpin = node.get_driver_pin(0);
      if (!pin2var.contains(dpin.get_class_index())) {
        const auto out_name = get_unique_decl_name(get_scaped_name(pin_wire_name(dpin)));
        const auto lat_name = get_unique_decl_name(get_scaped_name(absl::StrCat(out_name, "__en_latched")));
        pin2var.emplace(dpin.get_class_index(), out_name);
        pin2var_unsigned_.insert(dpin.get_class_index());
        clock_latch_vars_.emplace(node.get_class_index(), lat_name);
        note_src(fout, node);
        fout->append("wire ", out_name, ";\n");
        fout->append("reg ", lat_name, ";\n");
      }
      continue;
    }

    if (!node.has_out_edges() && !is_type_register(node)) {
      continue;
    }
    // A flop whose Q has no readers is still emitted by create_registers (it always
    // assigns `q <= ___next_q`), so it MUST get its `reg` declaration here too —
    // otherwise the netlist references an undeclared name (e.g. a_exmem_valid).
    // Same for a LATCH: create_registers calls process_latch
    // unconditionally, so a reader-less latch Q used to have its assignment
    // emitted with no declaration to go with it. is_type_register covers both;
    // Memory cannot reach this line (asserted just above).

    auto dpin = node.get_driver_pin(0);
    std::string name = get_scaped_name(pin_wire_name(dpin));
    bool out_unsigned = is_unsign(dpin);
    if (op == Ntype_op::Concat) {
      // A Concat is the one cell whose result is non-negative BY CONSTRUCTION:
      // every lane masks into its own window, so no lane's sign can escape, and
      // the value is the sum-of-windows in [0, 2^sum(w)). The pin is stamped
      // bits = sum(w) and `unsign` at creation. Force it here rather than
      // trusting stale metadata because a signed destination would reinterpret
      // a top-lane all-ones value as negative.
      out_unsigned = true;
    }

    if (op == Ntype_op::Mux || op == Ntype_op::Hotmux) {
      // (large-mux vector path disabled in the original; preserve.)
      // Both always get a declared dest var — process_mux/process_hotmux
      // assign it from inside the always_comb.
    } else if (op == Ntype_op::Sext) {
      auto b_dpin = get_driver(find_sink_pin(node, "b"));
      if (b_dpin.is_const()) {
        auto dpin2 = get_driver(find_sink_pin(node, "a"));
        if (!dpin2.is_invalid()) {
          std::string name2 = get_scaped_name(pin_wire_name(dpin2));
          // Sext changes how the finite input is interpreted only after the
          // input has reached the requested width.  Preserve the producer's
          // literal signedness here: declaring an unsigned u1 predicate as a
          // signed scalar turns 1 into -1 before a wider Sext assignment and
          // incorrectly fills every high bit with ones.
          bool out_unsigned2 = is_unsign(dpin2);
          add_to_pin2var(fout, dpin2, name2, out_unsigned2);
        }
      }
      auto nname = node_name_of(node);
      if (!nname.empty() && nname.front() != '_') {
        continue;
      }
    } else if (op == Ntype_op::Set_mask) {
      // Set_mask preserves the realization hint computed from its base/value.
      // Forcing every partial-write accumulator signed made a narrowed u13
      // carrier sign-extend into a u16 output when bit 12 was set.
      const auto terminal = setmask_terminal.at(dpin.get_class_index());
      add_to_pin2var(fout, terminal, get_scaped_name(pin_wire_name(terminal)), is_unsign(terminal));
      if (dpin.get_class_index() != terminal.get_class_index()) {
        // Copy before inserting: insertion can rehash pin2var and invalidate a
        // reference to the terminal string used as the mapped-value argument.
        const auto terminal_name = pin2var.at(terminal.get_class_index());
        pin2var.insert_or_assign(dpin.get_class_index(), terminal_name);
        if (pin2var_unsigned_.contains(terminal.get_class_index())) {
          pin2var_unsigned_.insert(dpin.get_class_index());
        }
      }
    } else if (dpin.is_const()) {
      auto final_expr = const_to_verilog(const_of(dpin));
      pin2expr.emplace(dpin.get_class_index(), Expr(final_expr, false));
    } else if (op == Ntype_op::Get_mask) {
      if (unsigned_mask_identity(node)) {
        continue;
      }
      auto a_spin = find_sink_pin(node, "a");
      name = get_scaped_name(absl::StrCat(unquote_prp_name(pin_wire_name(dpin)), "_u"));
      out_unsigned = true;
      auto a_dpin = get_driver(a_spin);
      if (!a_dpin.is_invalid() && !pin2var.contains(a_dpin.get_class_index())) {
        auto name2 = get_scaped_name(pin_wire_name(a_dpin));
        // A Get_mask changes the signedness of its RESULT, not its source.
        // Preserve the source hint: forcing an unsigned u1 comparator into a
        // signed scalar made true read as -1 before a later zero-extension.
        add_to_pin2var(fout, a_dpin, name2, is_unsign(a_dpin));
      }
    } else if (op == Ntype_op::AttrSet) {
      auto dpin_key = get_driver(find_sink_pin(node, "field"));
      I(dpin_key.is_const());
      auto key = const_of(dpin_key).to_field();

      bool dp_assign = str_tools::ends_with(key, "__dp_assign");

      hhds::Pin_class attr_dpin;
      if (dp_assign) {
        attr_dpin = get_driver(find_sink_pin(node, "value"));
      } else {
        attr_dpin = get_driver(find_sink_pin(node, "parent"));
      }
      std::string attr_name;
      if (attr_dpin.is_invalid()) {
        attr_name = "0";
      } else {
        attr_name = get_wire_or_const(attr_dpin);
        add_to_pin2var(fout, attr_dpin, attr_name, out_unsigned);
      }

      pin2expr.insert({dpin.get_class_index(), Expr(attr_name, false)});
      continue;
    } else if (!is_type_register(node)) {  // Flop/Fflop/Latch all declare their q as a reg
      auto nname = node_name_of(node);
      if (!nname.empty() && nname.front() != '_') {
        continue;
      }
      // Small bitwise expressions are cheaper to inline at two uses than to
      // materialize as another word-sized temporary. Keep the same expression
      // and precision rules as the single-use path.
      const bool bitwise = op == Ntype_op::And || op == Ntype_op::Or || op == Ntype_op::Xor;
      // Keep the shared net that breaks recursive expansion on a cycle.
      // Fan-IN degree: with one driver per sink pin, the in-edge count IS the
      // connected-sink-pin count, so count pins (no edge vector, early exit).
      const auto fanin_le2 = [&]() {
        int n = 0;
        for (const auto& sink : node.inp_sorted_pins()) {
          (void)sink;
          if (++n > 2) {
            return false;
          }
        }
        return true;
      };
      const int limit = bitwise && fanin_le2() && !comb_cycle.contains(node) ? 3 : 2;
      int fanout = 0;
      for (const auto& e : node.out_edges()) {
        (void)e;
        if (++fanout >= limit) {
          break;
        }
      }
      if (fanout < limit) {
        continue;
      }
    }

    add_to_pin2var(fout, dpin, name, out_unsigned);
  }

  // A combinational cycle needs an explicit net to stand on: otherwise a
  // consumer encountered before its producer walks the whole cycle in
  // get_expression, which detects the loop and returns an EMPTY expression.
  //
  // Only enough nets to BREAK each cycle, though -- not one per node. The
  // `comb_cycle` set above is computed in the STRICT model, where a Memory and a
  // Sub count as combinational, so an ordinary clocked array (write on posedge,
  // read back next cycle) reports its entire datapath as one cycle. Declaring
  // every member then materialized single-use temporaries that the inlining
  // rules had deliberately folded into their one consumer -- two dead 24-bit
  // nets on comb_array_const_index_read, which is what
  // //lhd/tests:width_scoreboard_test measures.
  //
  // Most such cycles are ALREADY broken by a net some rule above declared (here
  // the memory's own dout). So re-run the detection over just the nodes that are
  // still undeclared: `allowed` drops the declared ones, and an edge through a
  // dropped master is not counted, so a cycle that a declared net already cuts
  // simply does not come back. Whatever remains genuinely has no net on it.
  {
    absl::flat_hash_set<hhds::Class_index> undeclared;
    for (auto node : graph->body().nodes()) {
      const auto op = type_op_of(node);
      if (op == Ntype_op::Clock_cell || Ntype::has_multiple_driver_pins(op) || !node.has_out_edges()) {
        continue;
      }
      if (!pin2var.contains(node.get_driver_pin(0).get_class_index())) {
        undeclared.insert(node.get_class_index());
      }
    }
    absl::flat_hash_set<hhds::Node_class> residual;
    livehd::graph_util::word_level_cycle_nodes(graph, /*strict=*/true, residual, &undeclared);
    for (const auto& node : residual) {
      const auto op = type_op_of(node);
      if (op == Ntype_op::Clock_cell || Ntype::has_multiple_driver_pins(op) || !node.has_out_edges()) {
        continue;
      }
      const auto dpin = node.get_driver_pin(0);
      add_to_pin2var(fout, dpin, get_scaped_name(pin_wire_name(dpin)), is_unsign(dpin));
    }
  }

  // Bound the inlined expression size. An undeclared driver's text is copied
  // into its reader, so a chain of d single-use operators (`e = e ^ k` repeated)
  // builds texts of size 1, 2, ..., d: O(d^2) bytes and time, and a fanout-2
  // bitwise inline doubles the text per level. Give a net to any driver whose
  // inlined operator count reaches kMaxInlineOps; its readers then count it as
  // one leaf, so every emitted expression is bounded and cgen stays linear.
  // The cycles are broken above, so the undeclared inline cone is a DAG; the
  // postorder walk below memoizes each driver once.
  {
    constexpr int kMaxInlineOps = 64;
    absl::flat_hash_map<hhds::Class_index, int> weight;  // inlined operators under a driver
    const auto leaf
        = [&](const hhds::Pin_class& p) { return p.is_invalid() || p.is_const() || pin2var.contains(p.get_class_index()) || !expression_inlines(p); };
    std::vector<std::pair<hhds::Pin_class, bool>> stack;
    for (auto node : graph->body().nodes()) {
      const auto op = type_op_of(node);
      if (op == Ntype_op::Clock_cell || Ntype::has_multiple_driver_pins(op) || !node.has_out_edges()) {
        continue;
      }
      const auto root = node.get_driver_pin(0);
      if (leaf(root) || weight.contains(root.get_class_index())) {
        continue;
      }
      stack.emplace_back(root, false);
      while (!stack.empty()) {
        const auto [pin, expanded] = stack.back();
        stack.pop_back();
        const auto key = pin.get_class_index();
        if (weight.contains(key)) {
          continue;
        }
        const auto master = pin.get_master_node();
        if (!expanded) {
          stack.emplace_back(pin, true);
          for (const auto& sink : master.inp_sorted_pins()) {
            const auto drv = sink.get_driver_pin();
            if (!leaf(drv) && !weight.contains(drv.get_class_index())) {
              stack.emplace_back(drv, false);
            }
          }
          continue;
        }
        int w = 1;
        for (const auto& sink : master.inp_sorted_pins()) {
          const auto drv = sink.get_driver_pin();
          if (!leaf(drv)) {
            const auto it = weight.find(drv.get_class_index());
            w += it == weight.end() ? 1 : it->second;
          }
        }
        if (w >= kMaxInlineOps) {
          add_to_pin2var(fout, pin, get_scaped_name(pin_wire_name(pin)), is_unsign(pin));
        }
        weight.emplace(key, pin2var.contains(key) ? 0 : w);
      }
    }
  }

  // Second pass — a shift's AMOUNT operand must never be an inlined expression.
  //
  // The RHS of `<<` / `>>` / `>>>` is the one binary operand Verilog
  // SELF-determines: it does NOT inherit the expression's context width. A
  // declared variable (declared at bits_of, `signed` unless the pin is unsigned)
  // or a constant literal carries its full width and signedness there, but an
  // expression folded inline is evaluated at its own natural Verilog width —
  // max(operand widths) — and WRAPS.
  //
  // That silently truncated the length of a runtime bit-range select. For
  // `a#[base ..= base+len]` (and the `(1 << (len+1)) - 1` mask a Verilog round
  // trip produces) the amount is a Sum whose LiveHD pin is 5 bits (0..8) while
  // its inlined text `(get_mask_32_u + (2'sh1))` was only max(3,2) = 3 bits, so
  // len==7 shifted by 0 and the mask came out 0 — z read 0 where the golden kept
  // bits (witness a=0x100 base=7 len=7: gold 2, gate 0).
  //
  // Landing the amount in its own variable — rather than padding the text in
  // place — is what makes this correct for BOTH signednesses: a Verilog
  // assignment evaluates its RHS at the destination's width, and the declaration
  // decides whether the extension is zero or sign. An in-place `({N{1'b0}} | …)`
  // pad (the idiom the SHL *left* operand uses) forces the amount unsigned, which
  // zero-extends a negative index: `a[$signed(b) +: 4]` lowers to
  // `(a<<4) >>> (sext(b)+4)` and b = 3'b111 must shift by 3, not by 11.
  //
  // Runs as its own pass so it sees the FINAL pin2var: a Get_mask amount, a named
  // amount, or a fanout>=2 amount is already declared above and is left alone.
  for (auto node : graph->body().nodes()) {
    auto op = type_op_of(node);
    if (op != Ntype_op::SHL && op != Ntype_op::SRA) {
      continue;
    }
    if (!node.has_out_edges()) {
      continue;  // dead shift: no statement is emitted for it
    }
    auto amt_dpin = get_driver(find_sink_pin(node, "b"));
    if (amt_dpin.is_invalid() || amt_dpin.is_const() || pin2var.contains(amt_dpin.get_class_index())) {
      continue;
    }
    // A pin the first pass parked in pin2expr (AttrSet, an inlined const) has NO
    // assignment emitter: build_simple_expr returns {} for it, so declaring a
    // variable here would mint a wire nothing ever drives — and get_expression
    // prefers pin2var over pin2expr, so the shift would read that dangling net
    // (x in sim, an unconstrained amount after synthesis) instead of the alias
    // text. Leave those alone; the pre-existing inlined text is still correct
    // for them, just not width-declared.
    if (pin2expr.contains(amt_dpin.get_class_index())) {
      continue;
    }
    add_to_pin2var(fout, amt_dpin, get_scaped_name(pin_wire_name(amt_dpin)), is_unsign(amt_dpin));
  }

  // Third pass — a CLOCK (and a flop RESET) must never be an inlined
  // expression either.
  //
  // A clock lands in an EDGE EVENT CONTROL (`always @(posedge <x>)`) and in the
  // cgen_memory_* wrapper's `.clk()` port. Verilog accepts an expression there,
  // but OUR OWN front end does not: inou.slang's lower_ff_process takes only a
  // plain NamedValue and hard-errors `unsupported-clock` ("the clock must be a
  // plain signal") on anything else. So a DERIVED clock used once -- the shape
  // `gclk = clk_b and gate` in tests/equiv/mclk_derived, whose only reader is
  // the flop's clock_pin, hence fanout 1 -- was left undeclared by the first
  // pass, parked in pin2expr, and emitted as `always @(posedge (clk_b & gate))`:
  // Verilog that LiveHD could not read back. The memory paths are worse, since
  // get_wire_or_const ignores pin2expr entirely and emits a BARE UNDECLARED
  // name. Give the clock its own net; a hand-written golden spells it that way
  // too (`wire gclk; assign gclk = clk_b & gate;`).
  //
  // A flop RESET has the identical hazard, and the same two consumers: an
  // async reset lands in the edge event (`or posedge <x>`), and the sync level
  // test reads it through get_wire_or_const — which ignores pin2expr and emits
  // a bare undeclared name. A DERIVED reset used once is an ordinary shape (a
  // `negreset` inverter, a reset gated by a condition), and in a memory-only
  // design that inverter's single reader is this pin. It emitted `if (eq_32)`
  // against no such net.
  // (A Memory's own whole-array `reset` needs nothing here: every Sub/Memory
  // input driver is force-declared above.)
  //
  // Runs as its own pass so it sees the FINAL pin2var: a module-input clock or
  // reset, a flop-Q clock divider or a fanout>=2 driver is already declared
  // above and is left alone.
  for (auto node : graph->body().nodes()) {
    const auto op = type_op_of(node);
    if (!is_type_register(node) && op != Ntype_op::Memory) {
      continue;
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drv = sink.get_driver_pin();
      const auto pin_name = Ntype::get_sink_name(op, sink.get_port_id());
      if (!str_tools::ends_with(pin_name, "clock_pin") && pin_name != "reset_pin") {
        continue;
      }
      auto ctl_dpin = drv;
      if (ctl_dpin.is_invalid() || ctl_dpin.is_const() || pin2var.contains(ctl_dpin.get_class_index())) {
        continue;  // tied off, or already a declared net / module input
      }
      // Same hazard the second pass argues above: a pin parked in pin2expr has
      // NO assignment emitter, so declaring it would mint a net nothing drives
      // -- and get_expression prefers pin2var, so the flop would then clock off
      // a dangling `x`. Leave those with their inline text.
      if (pin2expr.contains(ctl_dpin.get_class_index())) {
        continue;
      }
      // A Clock_cell has no Verilog lowering at all and create_registers raises
      // a LOUD fatal for it. Declaring one here would replace that fatal with a
      // silent undriven net -- the dropped-clock-gate miscompile class.
      if (type_op_of(ctl_dpin.get_master_node()) == Ntype_op::Clock_cell) {
        continue;
      }
      add_to_pin2var(fout, ctl_dpin, get_scaped_name(pin_wire_name(ctl_dpin)), is_unsign(ctl_dpin));
    }
  }

  // Fourth pass — a Concat LANE VALUE must never be an inlined expression.
  //
  // Verilog SELF-DETERMINES every concatenation operand, so build_simple_expr
  // has to place each lane at EXACTLY its declared window width `w` (a
  // part-select when the operand is wider, a sized pad when it is narrower) or
  // every lane above it shifts. That adjustment needs the operand's width to be
  // KNOWN, and only two spellings carry one: a constant literal (folded in
  // place) and a DECLARED net (declared at bits_of -- see add_to_pin2var, which
  // decl_bits_of tracks). An expression folded inline instead self-determines at
  // its own natural Verilog width -- max over its operands -- which is neither
  // bits_of nor `w`, and nothing in the emitted text would reveal the mismatch.
  //
  // Runs as its own pass, and by construction BEFORE process_simple_node fills
  // pin2expr: that is what makes a Concat feeding another Concat's lane land in
  // a net of its own rather than as an inlined `{...}` of unknown width.
  for (auto node : graph->body().nodes()) {
    if (type_op_of(node) != Ntype_op::Concat) {
      continue;
    }
    if (!node.has_out_edges()) {
      continue;  // dead concat: no statement is emitted for it
    }
    for (const auto& lane : livehd::graph_util::concat_lanes(node)) {
      const auto& v = lane.value;
      if (v.is_invalid() || v.is_const() || pin2var.contains(v.get_class_index())) {
        continue;  // folded to a literal, or already a declared net / module input
      }
      // Same hazard the second and third passes argue above: a pin parked in
      // pin2expr has NO assignment emitter, so declaring it would mint a net
      // nothing drives -- and get_expression prefers pin2var over pin2expr, so
      // the lane would read that dangling net instead of the alias text.
      if (pin2expr.contains(v.get_class_index())) {
        continue;
      }
      add_to_pin2var(fout, v, get_scaped_name(pin_wire_name(v)), is_unsign(v));
    }
  }

  // Fifth pass — a DUPLICATED inline expression must stay small.
  //
  // The first pass leaves a bitwise cell with two readers inline at both
  // ("cheaper to inline at two uses than to materialize"), which copies its
  // whole inline cone into two statements. That is cheap only while the cone
  // is small, and nothing bounded it. A runtime-position bit write lowers to
  // `(prev & ((1 << pos) - 1)) | (shifted << pos)`, and in a chain of them (a
  // rolled loop writing `v#[i*K + n]` for n < K) each Or is read by the next
  // write's shift AND by the next write's low part: Or_k's inline text held
  // Or_{k-1}'s, every Set_mask line re-spelled the whole chain before it, and
  // the Verilog grew quadratically (141 MB at K=256).
  //
  // Weigh each inline cone as get_expression will spell it -- a cell is one
  // unit plus its operands; a declared net or wire name is one leaf, a literal
  // wider than 64 bits one unit per 16 bits -- and give a two-reader bitwise
  // cell whose cone outweighs the budget a net of its own. Its readers then
  // name it and the cones above restart from a leaf, so no text is copied more
  // than a bounded number of times and the output stays linear in the graph.
  // A cone within the budget keeps the first pass's inlining byte for byte.
  // The budget (~4 KB of text per copy) is deliberately loose: it cuts only
  // runaway re-spelling, so designs without such chains emit exactly the
  // Verilog they did before.
  // Runs last, so it weighs against the FINAL declarations of the passes above
  // (each one only cuts cones). The decision at a cell reads only its
  // operands' settled weights, so it does not depend on visit order.
  {
    constexpr int64_t kDupInlineBudget = 256;
    constexpr int64_t kWeightCap = int64_t{1} << 40;
    const auto is_inline = [&](const hhds::Pin_class& p) {
      return !p.is_invalid() && !p.is_const() && !pin2var.contains(p.get_class_index()) && !pin2expr.contains(p.get_class_index()) && expression_inlines(p);
    };
    // The cells the first pass inlines at two readers: bitwise, unnamed.
    const auto duplicated = [&](const hhds::Node_class& cell) {
      const auto op = type_op_of(cell);
      if (op != Ntype_op::And && op != Ntype_op::Or && op != Ntype_op::Xor) {
        return false;
      }
      if (const auto nname = node_name_of(cell); !nname.empty() && nname.front() != '_') {
        return false;
      }
      int readers = 0;
      for (const auto& e : cell.out_edges()) {
        (void)e;
        if (++readers >= 2) {
          return true;
        }
      }
      return false;
    };
    absl::flat_hash_map<pin_key_t, int64_t> weight;  // settled inline pins (1 once given a net)
    absl::flat_hash_set<pin_key_t> active;
    std::vector<hhds::Pin_class> to_declare;
    std::vector<std::pair<hhds::Pin_class, bool>> stack;
    for (auto node : graph->body().nodes()) {
      if (Ntype::has_multiple_driver_pins(type_op_of(node)) || !node.has_out_edges()) {
        continue;
      }
      const auto root = node.get_driver_pin(0);
      if (!is_inline(root) || weight.contains(root.get_class_index())) {
        continue;
      }
      // Explicit postorder worklist, like get_expression: a long chain must
      // not recurse through the host stack.
      stack.emplace_back(root, false);
      while (!stack.empty()) {
        const auto [pin, expanded] = stack.back();
        stack.pop_back();
        const auto key = pin.get_class_index();
        if (weight.contains(key)) {
          continue;
        }
        const auto cell = pin.get_master_node();
        if (!expanded) {
          if (!active.insert(key).second) {
            continue;  // reached again through itself: weighed as a leaf below
          }
          stack.emplace_back(pin, true);
          for (const auto& sink : cell.inp_sorted_pins()) {
            const auto drv = sink.get_driver_pin();
            if (is_inline(drv) && !weight.contains(drv.get_class_index()) && !active.contains(drv.get_class_index())) {
              stack.emplace_back(drv, false);
            }
          }
          continue;
        }
        int64_t w = 1;
        for (const auto& sink : cell.inp_sorted_pins()) {
          const auto drv = sink.get_driver_pin();
          int64_t dw = 1;
          if (drv.is_const()) {
            // A literal wider than 64 bits is spelled bit by bit, at up to the
            // reader's width (a Sum sizes its constants to the result): that
            // text is what a copy repeats, so it weighs ~16 bits per unit.
            const int64_t spelled = std::max<int64_t>(bits_of(drv), bits_of(pin));
            dw += spelled > 64 ? spelled / 16 : 0;
          } else if (is_inline(drv)) {
            const auto it = weight.find(drv.get_class_index());
            dw = it == weight.end() ? 1 : it->second;
          }
          w = std::min(kWeightCap, w + dw);
        }
        if (w > kDupInlineBudget && duplicated(cell)) {
          to_declare.push_back(pin);
          w = 1;
        }
        weight.emplace(key, w);
        active.erase(key);
      }
    }
    for (const auto& pin : to_declare) {
      add_to_pin2var(fout, pin, get_scaped_name(pin_wire_name(pin)), is_unsign(pin));
    }
  }
}

std::string Cgen_verilog::output_filename(std::string_view name) { return livehd::unit_file_stem(name) + ".v"; }

Cgen_verilog::Declarations Cgen_verilog::declarations(hhds::Graph* graph) {
  Cgen_verilog gen("");
  auto scratch = std::make_shared<File_output>("");
  scratch->abort();  // Gather the declaration tables without writing Verilog.
  gen.structural_wiring_ = structural_wiring_graph(graph);
  gen.create_module_io(scratch, graph);
  gen.reserve_instance_names(graph);
  gen.create_locals(scratch, graph);
  // A register file lowered to flops remains a module instance, but
  // sub_instance_name reserves its reversible name in the memory table.
  gen.sub_instance_names_.merge(gen.memory_instance_names_);
  return {std::move(gen.sub_instance_names_), std::move(gen.pin2var)};
}

std::string Cgen_verilog::do_from_graph(const std::shared_ptr<hhds::Graph>& graph) {
  livehd::graph_util::require_sized_design(*graph, "inou.cgen.verilog");
  LHD_BENCH("pass", "cgen.verilog", graph->get_name());

  assert(nrunning == 0);
  ++nrunning;

  // NOTHING here mutates `graph`. A false comb loop through a pure-comb instance
  // used to be repaired by dissolving the instance, purely so this emitter could
  // get a whole-graph topological order for its single always_comb; that order
  // is now computed read-only in create_combinational, which closes the block at
  // the instance instead. Native loop groups remain compact in the graph;
  // create_subs realizes their logical calls exclusively in private emission maps.

  pin2var.clear();
  pin2var_unsigned_.clear();
  io_decl_bits_.clear();
  pin2expr.clear();
  mux2vector.clear();
  declared_name_counts.clear();
  sub_instance_names_.clear();
  memory_instance_names_.clear();
  loop_instance_names_.clear();
  loop_output_vars_.clear();
  loop_output_unsigned_.clear();  // written and read as a pair with loop_output_vars_
  loop_input_exprs_.clear();
  clock_latch_vars_.clear();
  map_segments_.clear();
  mem_wrappers_emitted_.clear();
  pad_outputs_.clear();

  auto relative_path = output_filename(graph->get_name());
  const auto filename = odir.empty() ? relative_path : absl::StrCat(odir, "/", relative_path);

  auto fout = std::make_shared<File_output>(filename);

  // Module anchor: any io node tolg stamped with the declaration's SourceId.
  module_anchor_ = hhds::Node_class();
  if (auto gio0 = graph->get_io(); gio0 && srcmap) {
    auto pick = [&](const auto& decls, bool is_input) {
      for (const auto& d : decls) {
        auto pin = is_input ? graph->get_input_pin(d.name) : graph->get_output_pin(d.name);
        if (!pin.is_invalid() && pin.get_master_node().attr(hhds::attrs::srcid).has()) {
          module_anchor_ = pin.get_master_node();
          return true;
        }
      }
      return false;
    };
    if (!pick(gio0->get_input_pin_decls(), true)) {
      pick(gio0->get_output_pin_decls(), false);
    }
  }

  note_module(fout);
  fout->append("/* verilator lint_off WIDTH */\n");
  note_module(fout);
  fout->append("module ", get_scaped_name(flat_module_name(graph->get_name())), "(\n");

  hhds::Graph* g = graph.get();
  structural_wiring_ = structural_wiring_graph(g);
  create_module_io(fout, g);
  if (auto program = g->get_input_node().attr(livehd::attrs::simulation_init); program.has() && !program.get().empty()) {
    fout->append("// synthesis translate_off\ninitial ", livehd::sim_ir::sv_statement(livehd::sim_ir::decode(program.get())), "// synthesis translate_on\n");
  }

  reserve_instance_names(g);
  create_locals(fout, g);
  if (structural_wiring_) {
    // Materialize every wiring result. Inline expressions can contain casts
    // and context-dependent widths that structural Verilog readers do not
    // support; explicit finite nets make those conversions bit connections.
    for (auto node : g->body().nodes()) {
      const auto op = type_op_of(node);
      if (op == Ntype_op::Sub || op == Ntype_op::Memory || !node.has_out_edges()) {
        continue;
      }
      const auto pin = node.get_driver_pin(0);
      add_to_pin2var(fout, pin, get_scaped_name(pin_wire_name(pin)), is_unsign(pin));
    }
  }
  create_memories(fout, g);
  create_subs(fout, g);
  create_clock_cells(fout, g);

  if (structural_wiring_) {
    create_structural_wiring(fout, g);
  } else {
    create_combinational(fout, g);
    create_outputs(fout, g);
  }
  create_pads(fout);
  create_registers(fout, g);

  note_module(fout);
  fout->append("endmodule\n");

  write_srcmap(fout, filename, graph->source_locator());

  --nrunning;
  return relative_path;
}
