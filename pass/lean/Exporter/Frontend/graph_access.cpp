// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "graph_access.hpp"

#include <exception>
#include <limits>
#include <sstream>
#include <vector>

#include "hlop/readmem.hpp"
#include "memory_ports.hpp"

namespace lean_pass {
[[noreturn]] void fatal(const LeanCtx& /*ctx*/, const std::string& msg) { throw Emit_error("[ERROR] pass.lean: " + msg); }

Node_pin resolve_resize_chain(const Node_pin& start) {
  Node_pin cur = start;
  for (int guard = 0; guard < 32; ++guard) {
    if (cur.is_invalid() || pin_is_input(cur) || pin_is_const(cur)) {
      return cur;
    }
    auto n = pin_node(cur);
    auto op = node_op(n);
    auto es = inp_edges_ordered(n);
    if (op == Ntype_op::Or && es.size() == 1) {
      cur = es[0].driver;  // arity-1 Or is the emitter's resize
      continue;
    }
    if (op == Ntype_op::Sext) {
      // `Sext(a, b)` keeps the low `b` bits of `a` and sign-extends from bit
      // b-1. For a ONE-BIT source and positive amount/result width, both bit
      // zero and the nonzero predicate equal the source condition. Amount 1
      // replicates the source bit; larger amounts zero-extend it before the
      // sign extension and still preserve that condition. See the universal
      // SextCondition.lean audit. Wider sources are not followed: truncation
      // to `b` bits can discard the only set bit. The amount must be a known
      // constant of at least one; a zero amount produces zero.
      //
      // This is the wrapper CVA6's controller and CORE-ET's CSR blocks put
      // between `rst_ni` and an asynchronous reset pin; without it the flop is
      // refused as "not driven by a primary input".
      const auto source = livehd::graph_util::get_driver_of_sink_name(n, "a");
      const auto amount = livehd::graph_util::get_driver_of_sink_name(n, "b");
      if (!source.is_invalid() && raw_pin_width(source) == 1 && !amount.is_invalid() && pin_is_const(amount)) {
        const auto bits = pin_const_value(amount);
        if (bits.is_just_i64() && bits.to_just_i64() >= 1) {
          cur = source;
          continue;
        }
      }
      return cur;
    }
    if (op == Ntype_op::Get_mask) {
      const auto range = livehd::graph_util::bit_range(n);
      const auto source = livehd::graph_util::get_driver_of_sink_name(n, "a");
      // A zero-based window covering the source is the new representation
      // of the old all-ones-mask resize. A narrower window is not transparent.
      if (range && !source.is_invalid() && range->first == 0 && raw_pin_width(source) > 0 && static_cast<uint32_t>(range->second) >= raw_pin_width(source)) {
        cur = source;
        continue;
      }
    }
    return cur;
  }
  return cur;
}

std::string sink_pin_name(const Edge& edge) { return sink_pin_name(edge.sink); }

uint32_t raw_pin_width(const Node_pin& pin) { return static_cast<uint32_t>(livehd::graph_util::bits_of(pin)); }

uint32_t raw_node_width(const Node& node) { return raw_pin_width(node.create_driver_pin(0)); }

bool node_output_is_signed(const Node& node) {
  auto n = node;
  auto dpin = n.create_driver_pin(0);
  return !dpin.is_invalid() && !livehd::graph_util::is_unsign(dpin);
}

void check_width(const LeanCtx& ctx, const Node& node, uint32_t w, std::string_view what) {
  if (w == 0) {
    fatal(ctx, "node n_" + std::to_string(node_id(node)) + " (" + std::string(what) + ") has zero width; Lean BitVec generation requires positive widths.");
  }
  if (w > ctx.max_width) {
    fatal(ctx, "node n_" + std::to_string(node_id(node)) + " (" + std::string(what) + ") has width " + std::to_string(w)
                   + " > max_width=" + std::to_string(ctx.max_width));
  }
}

uint32_t pin_width(const LeanCtx& ctx, const Node_pin& pin, const Node& owner) {
  auto w = raw_pin_width(pin);

  if (pin_is_const(pin)) {
    const auto v = pin_const_value(pin);
    if (w == 0) {
      // UNSIZED constant: the value carries the width.  Returning 1 here (as this
      // did) modeled `0x6000000` as a single bit, i.e. as 0 -- and because the
      // fast model and the certificate share this function they truncated
      // IDENTICALLY, so step 5 proved and the LEC gate (which compares RTL to
      // LGraph, not the model to either) never looked.  The result was a model
      // that silently disagreed with the RTL and passed both gates.
      const auto iw = intrinsic_const_width(v);
      if (static_cast<size_t>(iw) > ctx.max_width) {
        fatal(ctx, "node n_" + std::to_string(node_id(owner)) + ": unsized constant needs " + std::to_string(iw)
                       + " bits > max_width=" + std::to_string(ctx.max_width));
      }
      return iw;
    }
    if (static_cast<size_t>(w) > ctx.max_width) {
      // Do NOT fall back to 1: silently remodeling a too-wide constant as one bit
      // is the same failure in a different disguise.
      fatal(ctx, "node n_" + std::to_string(node_id(owner)) + ": constant pin width " + std::to_string(w) + " > max_width=" + std::to_string(ctx.max_width));
    }
    // DECLARED width: honour it, but only if it can hold the value.  A value
    // above its declared unsigned width makes the attribute "a lie" and
    // "downstream emit/LEC silently diverges" -- graph/node_util.hpp:323 asserts
    // exactly this in debug builds.  Refuse rather than widen (which would
    // contradict the graph) or truncate (which would drop real bits).
    if (ctx.strict && !v.has_unknowns() && !v.is_negative() && intrinsic_const_width(v) > static_cast<uint32_t>(w)) {
      fatal(ctx, "node n_" + std::to_string(node_id(owner)) + ": constant pin declares width " + std::to_string(w)
                     + " but its value needs " + std::to_string(intrinsic_const_width(v))
                     + " bits (graph/node_util.hpp:323 -- the bits attribute does not hold the value). "
                       "Fix or explicitly truncate this constant upstream; pass.lean will not guess.");
    }
    return static_cast<uint32_t>(w);
  }

  if (w == 0 || static_cast<size_t>(w) > ctx.max_width) {
    if (ctx.strict) {
      check_width(ctx, owner, w, "pin");
    }
    return 1;
  }
  return static_cast<uint32_t>(w);
}

uint32_t data_dep_width(const LeanCtx& ctx, const Node_pin& pin, const Node& owner, uint32_t op_w) {
  const auto pw = pin_width(ctx, pin, owner);
  if (!pin_is_const(pin)) {
    return pw;
  }
  return std::max(pw, op_w);
}

uint32_t node_width(const LeanCtx& ctx, const Node& node) {
  auto w = raw_node_width(node);
  check_width(ctx, node, w, "node");
  return static_cast<uint32_t>(w);
}

uint32_t ceil_log2_u64(uint64_t v) {
  if (v <= 1) {
    return 1;
  }
  --v;
  uint32_t w = 0;
  while (v != 0) {
    ++w;
    v >>= 1;
  }
  return w == 0 ? 1 : w;
}

int64_t const_pin_int(const LeanCtx& ctx, const Node_pin& pin, const Node& owner, std::string_view field) {
  if (!pin_is_const(pin)) {
    fatal(ctx, "Memory node n_" + std::to_string(node_id(owner)) + " has non-constant " + std::string(field) + " policy pin.");
  }
  auto v = pin_const_value(pin);
  if (!v.is_just_i64()) {
    fatal(ctx, "Memory node n_" + std::to_string(node_id(owner)) + " has non-integer " + std::string(field) + " policy pin.");
  }
  return v.to_just_i64();
}

int64_t const_pin_int_or(const Node_pin& pin, int64_t dflt) {
  if (!pin_is_const(pin)) {
    return dflt;
  }
  auto v = pin_const_value(pin);
  return v.is_just_i64() ? v.to_just_i64() : dflt;
}

// The matrix no longer fits one integer, so render it: exact bits while they
// are readable, and a shape-plus-census once they are not.  A diagnostic that
// printed only a truncated low word would be worse than useless on exactly the
// wide memories this representation exists for.
std::string fwd_rows_text(const Memory_info& mi) {
  size_t set = 0, cells = 0;
  for (const auto& row : mi.fwd_rows) {
    cells += row.size();
    for (const auto bit : row) {
      set += bit ? 1 : 0;
    }
  }
  std::ostringstream oss;
  if (cells == 0) {
    return "none";
  }
  if (cells <= 64) {
    for (size_t r = 0; r < mi.fwd_rows.size(); ++r) {
      oss << (r ? "," : "");
      for (const auto bit : mi.fwd_rows[r]) {
        oss << (bit ? '1' : '0');
      }
    }
    return oss.str();
  }
  oss << mi.fwd_rows.size() << "x" << (mi.fwd_rows.empty() ? 0 : mi.fwd_rows[0].size()) << " set=" << set;
  for (size_t r = 0; r < mi.fwd_rows.size(); ++r) {
    for (size_t w = 0; w < mi.fwd_rows[r].size(); ++w) {
      if (mi.fwd_rows[r][w]) {
        oss << " first=(" << r << "," << w << ")";
        return oss.str();
      }
    }
  }
  return oss.str();
}

std::string memory_policy_summary(const Memory_info& mi) {
  std::ostringstream oss;
  oss << "memory node n_" << mi.nid << " bits=" << mi.bits << " size=" << mi.size << " addr_width=" << mi.addr_width << " type=" << mi.type
      << " fwd=" << fwd_rows_text(mi) << " undef=" << (mi.undef ? 1 : 0) << " posclk=" << mi.posclk << " wensize=" << mi.wensize
      << " rdports=" << mi.read_ports.size() << " wrports=" << mi.write_ports.size();
  return oss.str();
}

Memory_info parse_memory_info(LeanCtx& ctx, const Node& node) {
  Memory_info mi;
  mi.node = node;
  mi.nid = node_id(node);

  // The `fwd` constant, kept WHOLE across the walk and shaped into rows after
  // it.  `Dlop` is move-only and an Invalid one cannot be bit-tested, so the
  // flag records whether a constant was actually seen -- an absent `fwd` pin
  // means read-first, which is an all-clear matrix, not an unreadable one.
  Dlop fwd_const;
  bool fwd_seen = false;
  Dlop undef_const;
  bool undef_seen = false;

  const auto stride = static_cast<size_t>(Ntype::Memory_port_stride);
  for (const auto& e : inp_edges_ordered(node)) {
    const auto raw_pid = static_cast<size_t>(e.sink.get_port_id());
    const auto pname = std::string(Ntype::get_sink_name(Ntype_op::Memory, raw_pid % stride));
    const auto port_id = raw_pid / stride;
    if (mi.ports.size() <= port_id) {
      mi.ports.resize(port_id + 1);
    }
    mi.ports[port_id].port_id = port_id;

    if (pname == "bits") {
      const auto v = const_pin_int(ctx, e.driver, node, pname);
      if (v <= 0) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " has non-positive bits.");
      }
      mi.bits = static_cast<uint32_t>(v);
    } else if (pname == "size") {
      const auto v = const_pin_int(ctx, e.driver, node, pname);
      if (v <= 0) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " has non-positive size.");
      }
      mi.size = static_cast<uint64_t>(v);
    } else if (pname == "wensize") {
      const auto v = const_pin_int(ctx, e.driver, node, pname);
      if (v < 0) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " has negative wensize.");
      }
      mi.wensize = static_cast<uint32_t>(v);
    } else if (pname == "type") {
      mi.type = const_pin_int(ctx, e.driver, node, pname);
    } else if (pname == "fwd") {
      // NOT lenient: `fwd` IS load-bearing (memory_raw_read_port picks the
      // pre- or post-write image from it).  A non-constant driver must be
      // refused where it is observable -- see the post-loop check -- not
      // defaulted to read-first.
      //
      // The VALUE is kept WHOLE here and shaped into per-read rows after the
      // walk: the row stride is the write-port count, and that is only known
      // once every port pin has been seen.  No i64 window is taken, so a matrix
      // of any width survives to be read bit by bit below.
      if (pin_is_const(e.driver)) {
        fwd_const = pin_const_value(e.driver);
        fwd_seen = true;
      } else {
        mi.fwd_known = false;
      }
    } else if (pname == "undef") {
      // ordering="none": the read-during-write window is UNDEFINED (graph/cell.cpp
      // pid 15). Kept WHOLE, like `fwd`, and shaped into per-read rows after the
      // walk; the lowering reads the undefined bits from a free input (decision
      // #8). A non-constant driver on this comptime pin is refused below.
      mi.undef = true;
      if (pin_is_const(e.driver)) {
        undef_const = pin_const_value(e.driver);
        undef_seen = true;
        mi.undef = !undef_const.is_known_false();
      }
    } else if (pname == "posclk") {
      mi.posclk = const_pin_int_or(e.driver, 1);  // unused in async emission; tolerate non-const
    } else if (pname == "rdport") {
      // {0 = write, 1 = async read, 2 = sync read}. Widened from a boolean, so
      // the truthiness test still answers "is this a read port".
      const auto rd = const_pin_int(ctx, e.driver, node, pname);
      mi.ports[port_id].rdport = rd != 0;
      // Only a 2 states SYNC by itself. A 1 means "this is a read port" and
      // leaves the timing to the cell-global `type` -- the encoding every
      // graph written before the widening uses, and the one the hand-built
      // scanner fixtures use. `finalize` below folds `type` in; doing it here
      // would depend on pin visit order.
      mi.ports[port_id].rd_sync = rd == Ntype::Memory_rdport_sync;
    } else if (pname == "addr") {
      mi.ports[port_id].addr = e.driver;
    } else if (pname == "din") {
      mi.ports[port_id].din = e.driver;
    } else if (pname == "enable") {
      mi.ports[port_id].enable = e.driver;
    } else if (pname == "clock_pin") {
      mi.ports[port_id].clock = e.driver;
    } else if (pname == "initial") {
      mi.init_pin = e.driver;
    } else if (pname == "update") {
      mi.update_pin = e.driver;
    } else if (pname == "update_enable") {
      mi.update_enable_pin = e.driver;
    } else if (pname == "reset") {
      mi.bulk_reset_pin = e.driver;
    } else {
      // No silent drop: graph/cell.cpp gives the Memory cell pids 0..15 and the
      // arms above now cover all of them, so reaching here means the cell grew a
      // pin this pass has never seen.
      fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + ": unknown Memory pin `" + pname + "` (raw pid " + std::to_string(raw_pid) + ") is driven.");
    }
  }

  if (mi.bits == 0 || mi.size == 0) {
    fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " is missing constant bits/size policy.");
  }
  // pass.bitwidth proves every port address inside [0, size) and records it on
  // the node (Bitwidth::check_mem_address). Without that proof an address may
  // reach a word the memory does not have -- the certificate's table is
  // 2^addr_width words, and the address resize below wraps a wider index --
  // so no certificate is written. `--set sim.debug=true` lets a debug simulator
  // run unproven memories with a run-time check; it cannot make a certificate.
  if (!node.attr(livehd::attrs::mem_address_proven).has()) {
    fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " (size " + std::to_string(mi.size)
                   + "): pass.bitwidth did not prove every port address inside [0, size), so no certificate is written"
                   + (node.attr(livehd::attrs::mem_address_declared).has()
                          ? " (one is bounded only by a declared range: declare that index by its bits, `i:U8`, and use `mem[i % size]`)"
                          : " (was the design compiled with --set sim.debug=true?)"));
  }
  check_width(ctx, node, mi.bits, "memory data");
  mi.addr_width = ceil_log2_u64(mi.size);
  if (mi.addr_width == 0 || mi.addr_width > ctx.max_width) {
    fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " has unsupported address width " + std::to_string(mi.addr_width));
  }
  if (mi.wensize == 0) {
    mi.wensize = 1;
  }
  if (mi.bits % mi.wensize != 0) {
    fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " has bits not divisible by wensize: bits=" + std::to_string(mi.bits)
                   + " wensize=" + std::to_string(mi.wensize));
  }

  // A WHOLE-ARRAY cell (`update`/`update_enable`/`reset` driven; refused by
  // name below) carries the cell's clock on port 0 with no addr/din/enable.
  // That port is the cell's clock, not a malformed write port, so it must not
  // be refused here before the whole-array refusal can name the shape.
  const bool whole_array = !mi.update_pin.is_invalid() || !mi.update_enable_pin.is_invalid() || !mi.bulk_reset_pin.is_invalid();
  // Which port blocks are accesses, and their read and write ordinals, come
  // from graph_util::memory_accesses (graph/memory_ports.hpp), the numbering
  // lg2lnast and cgen decode by. The classifier is pass.lean's own. A resize
  // gap (a port_id that never appeared on any sink) is neither a read nor a
  // write, so a sparse port map is not mistaken for a malformed write. A block
  // that carries only a clock is a port here unless the cell is whole-array
  // (lg2lnast skips it), and is refused below as a write without an address.
  using livehd::graph_util::Memory_access;
  const auto access_of = [whole_array](const Memory_port_info& p) {
    if (p.addr.is_invalid() && p.din.is_invalid() && p.enable.is_invalid() && (whole_array || p.clock.is_invalid())) {
      return Memory_access::absent;
    }
    return p.rdport ? Memory_access::read : Memory_access::write;
  };
  // Checked in port order: the first faulty block is the one reported.
  for (size_t idx = 0; idx < mi.ports.size(); ++idx) {
    auto& p = mi.ports[idx];
    p.port_id = idx;
    const auto access = access_of(p);
    if (access == Memory_access::read) {
      if (p.addr.is_invalid()) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " read port missing addr.");
      }
      if (p.enable.is_invalid()) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " read port missing enable.");
      }
    } else if (access == Memory_access::write) {
      if (p.addr.is_invalid()) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " write port missing addr.");
      }
      if (p.enable.is_invalid()) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " write port missing enable.");
      }
      if (p.din.is_invalid()) {
        fatal(ctx, "Memory node n_" + std::to_string(mi.nid) + " write port missing din.");
      }
    }
  }
  const auto accesses = livehd::graph_util::memory_accesses(mi.ports, access_of);
  mi.read_ports = accesses.reads;
  mi.write_ports = accesses.writes;

  // Read ordinal k's data comes out of driver pin `writes + k`
  // (graph_util::memory_read_output, cgen's create_driver_pin(n_wr_ports +
  // n_rd_pos)). Consumers of a multi-read memory connect to these per-port
  // driver pins; the emitter binds n_<mem>_p<pid> to match.
  const auto n_writes = static_cast<int>(mi.write_ports.size());
  for (size_t k = 0; k < mi.read_ports.size(); ++k) {
    mi.ports[mi.read_ports[k]].driver_pid = static_cast<uint32_t>(livehd::graph_util::memory_read_output(n_writes, static_cast<int>(k)));
  }

  // ---------------------------------------------------------------------------
  // Initialization / whole-array classification.  Deliberately AFTER the pin
  // walk, the port split and `addr_width`, so every diagnostic below can report
  // the real shape.
  // ---------------------------------------------------------------------------
  mi.whole_array = whole_array;
  if (whole_array) {
    // A WHOLE-ARRAY cell (decision #2; graph/cell.cpp pins 11-14): `update` is
    // one bulk next-state bus loaded when `update_enable` is set (absent:
    // always), the port writes override it, and `reset` (active high) restores
    // `init` -- a runtime bus or a constant; absent, 0 -- over both. The
    // certificate spells that as image operators (memory_lowering.cpp). An
    // ASYNCHRONOUS reset (memory_async_reset) also acts with no clock edge:
    // DCERT3's `asyncImg` and a reset-applied read (memory_lowering).
    if (const auto a = node.attr(livehd::attrs::memory_async_reset); a.has() && a.get() != 0) {
      mi.async_reset = !mi.bulk_reset_pin.is_invalid();
    }
    if (!mi.bulk_reset_pin.is_invalid() && !mi.init_pin.is_invalid()) {
      if (livehd::graph_util::memory_image_of(node)) {
        fatal(ctx, memory_policy_summary(mi)
                       + ". this WHOLE-ARRAY cell restores a FILE PRELOAD on `reset`; pass.lean reads a preload as "
                         "power-on contents only.");
      }
      mi.reset_bus_pin = mi.init_pin;
    }
  }

  // A runtime `init` is a whole-array cell's reset bus and nothing else (cgen
  // and pass/lec read it only under `reset`; with no `reset` they ignore it).
  // Only a CONSTANT one is also power-on contents, read below.
  const bool init_is_contents = !mi.init_pin.is_invalid() && !(whole_array && !pin_is_const(mi.init_pin));
  if (init_is_contents) {
    // A FILE PRELOAD: `initial` is a constant STRING, the memory image command
    // (`$readmemh`/`$readmemb`, Pyrope's readmem; graph/node_util.hpp
    // memory_image_of). The file is read HERE, at export, one word per entry; a
    // literal initializer is unpacked from its constant. Both fill the same
    // `rom_contents`.
    const auto image = livehd::graph_util::memory_image_of(node);
    // A memory with NO write port is an immutable table (`memConst`). One WITH
    // write ports is RAM WITH INITIAL CONTENTS: the same words, read below in
    // the same way, become its POWER-ON image (DCERT3 `MemoryDesc.init`), which
    // every runner's start state takes (`initMemsOf`). Not a step value: a
    // Memory `initial` is power-on contents, never a reset (graph/cell.cpp).
    const bool writable = !mi.write_ports.empty() || whole_array;  // a whole-array cell is never a ROM
    if (!pin_is_const(mi.init_pin)) {
      fatal(ctx, memory_policy_summary(mi)
                     + ". `init` is driven by a NON-CONSTANT pin; contents must be comptime for the immutable-table "
                       "model.");
    }
    if (mi.type == 2) {
      // encode.cpp:3466 models a type-2 array's init as a per-cycle BASE value
      // that writes then override -- combinational-array semantics, not a
      // persistent ROM.  With no write ports the two coincide, but saying so
      // here would bake an unproven coincidence into the model.
      fatal(ctx, memory_policy_summary(mi)
                     + ". `init` on a type=2 COMBINATIONAL array is a per-cycle base value that writes override "
                       "(pass/lec/encode.cpp:3466), which is not the persistent-ROM model. Refusing pending "
                       "combinational-array semantics.");
    }
    if (!(mi.type == 0 || mi.type == 1)) {
      fatal(ctx, memory_policy_summary(mi) + ". `init` on unsupported memory type " + std::to_string(mi.type) + ".");
    }

    // The file is read as `lhd sim` reads it at power-on (inou/cgen/cgen_sim.cpp:
    // fill with 0, then load; hlop/readmem.hpp parses): an entry the file does
    // not name is 0, a word wider than an entry keeps its low bits, and an X/Z
    // digit is four-valued contents, refused below like a literal's. The path
    // is opened as written: an SV filename keeps runtime-cwd semantics (the
    // slang reader records it unresolved), so a relative one is relative to the
    // directory `lhd` runs in.
    std::vector<std::string> file_words(image ? static_cast<size_t>(mi.size) : 0, "0");
    const Dlop iv = [&]() -> Dlop {
      if (!image) {
        return pin_const_value(mi.init_pin);
      }
      std::vector<hlop::Memory_image_word> words;
      try {
        words = hlop::read_memory_image(image->path, image->radix, static_cast<int>(mi.bits), static_cast<size_t>(mi.size));
      } catch (const std::exception& ex) {
        fatal(ctx, memory_policy_summary(mi) + ". `init` is a FILE PRELOAD that cannot be read (" + ex.what()
                       + "; a relative path is opened from the directory `lhd` runs in).");
      }
      for (const auto& w : words) {
        const auto entry = Dlop::from_pyrope("0ub" + w.binary);
        if (entry->has_unknowns()) {
          fatal(ctx, memory_policy_summary(mi) + ". the file preload `" + image->path + "` has X/Z digits at entry " + std::to_string(w.address)
                         + "; the strict certificate rejects four-valued contents.");
        }
        file_words[w.address] = w.binary;
      }
      return *Dlop::create_integer(0);
    }();
    if (iv.has_unknowns()) {
      fatal(ctx, memory_policy_summary(mi) + ". `init` has X/Z bits; the strict certificate rejects four-valued contents.");
    }

    // Arbitrary-width unpack.  `init` is `size*bits` wide -- 1600 bits for a
    // 64x25 table, 6656 for 256x26 -- so NEVER `to_just_i64()` (it asserts above
    // 62 bits, hlop/dlop.cpp:2667).  Row-major, entry 0 in the low `bits`
    // (graph/cell.cpp:235); same recipe as cgen_verilog.cpp:1430-1433.
    const auto mask = Dlop::get_mask_value(static_cast<int>(mi.bits));
    mi.rom_contents.reserve(static_cast<size_t>(mi.size));
    for (uint64_t i = 0; i < mi.size; ++i) {
      auto entry = image ? Dlop::from_pyrope("0ub" + file_words[i])
                         : iv.sra_op(*Dlop::create_integer(static_cast<int64_t>(i) * static_cast<int64_t>(mi.bits)))->and_op(*mask);
      if (entry->is_known_zero()) {
        mi.rom_contents.emplace_back("0");
      } else if (entry->is_just_i64()) {
        mi.rom_contents.emplace_back(std::to_string(entry->to_just_i64()));
      } else {
        mi.rom_contents.emplace_back(entry->to_decimal_string());
      }
    }

    // Self-check: REPACK every entry and compare against the hydrated constant,
    // truncated to size*bits.  `compileDesign_correct` says the compiled program
    // means what the DesignCert says -- it cannot know whether this C++ unpacked
    // the table correctly, so a wrong extraction would be PROVED CORRECT against
    // the wrong contents.  Checked over every entry, not sampled.
    if (image) {
      for (uint64_t i = 0; i < mi.size; ++i) {
        if (!Dlop::from_pyrope(mi.rom_contents[i])->is_known_eq(*Dlop::from_pyrope("0ub" + file_words[i]))) {
          fatal(ctx, memory_policy_summary(mi) + ". INTERNAL: entry " + std::to_string(i)
                         + " of the file preload does not read back as the word in the file. Refusing rather than emitting "
                           "contents that would be proved correct against the wrong ones.");
        }
      }
    } else {
      auto repacked = Dlop::create_integer(0);
      for (uint64_t i = 0; i < mi.size; ++i) {
        auto entry = iv.sra_op(*Dlop::create_integer(static_cast<int64_t>(i) * static_cast<int64_t>(mi.bits)))->and_op(*mask);
        repacked = repacked->or_op(*entry->shl_op(*Dlop::create_integer(static_cast<int64_t>(i) * static_cast<int64_t>(mi.bits))));
      }
      const auto total = Dlop::get_mask_value(static_cast<int>(mi.size * mi.bits));
      const auto want = iv.and_op(*total);
      if (!repacked->and_op(*total)->same_repr(*want)) {
        fatal(ctx, memory_policy_summary(mi)
                       + ". INTERNAL: ROM contents failed the repack self-check -- the unpacked entries do not "
                         "reassemble into the `init` constant. Refusing rather than emitting a table that would be "
                         "proved correct against the wrong contents.");
      }
    }

    if (writable) {
      mi.init_contents = std::move(mi.rom_contents);
      mi.rom_contents.clear();
    } else {
      mi.is_rom = true;
    }
  }

  // posclk = 2 (Ntype::Memory_posclk_mixed): the ports commit on DIFFERENT
  // clock edges. A DesignCert memory commits on one edge, and `posclk != 0`
  // below would read 2 as rising, moving every falling-edge port to the rising
  // edge. Measured: a negedge write port fed by a posedge register stored the
  // previous period's value, 6 of 8 periods wrong against Icarus. pass.single_edge
  // skips such a memory ("no negedge state"), so nothing upstream normalizes it.
  if (mi.posclk == Ntype::Memory_posclk_mixed) {
    fatal(ctx,
          memory_policy_summary(mi)
              + ". The memory's ports commit on DIFFERENT clock edges (`posclk` = 2, Memory_posclk_mixed); a certificate "
                "memory commits on one edge, and reading 2 as rising would silently move the falling-edge ports. "
                "Split the memory by edge in the RTL, or blackbox it.");
  }

  // type 2 = a COMBINATIONAL array (Pyrope `mut`/`const`): no clock and no
  // state across cycles, and every read sees every write of the cycle (upass
  // lowers it writes-before-reads; its `fwd` = 1 is a placeholder, "the matrix
  // is irrelevant"). The persistent-RAM model below would keep the array across
  // cycles and read `fwd` as a per-port matrix, so a second read port missed the
  // cycle's write: measured 8 of 8 periods wrong on a two-read array that
  // `lhd sim` gets right. Refused until it has its own lowering.
  if (mi.type == Ntype::Memory_type_array) {
    fatal(ctx,
          memory_policy_summary(mi)
              + ". type=2 is a COMBINATIONAL array: no state across cycles, and every read sees every write of the "
                "cycle. pass.lean's memory model is a persistent RAM with a per-port forwarding matrix, which is a "
                "different function. Refusing until combinational arrays have their own lowering.");
  }

  // type 0 = async read (combinational read of the stored array); type 1 =
  // sync-read (registered read data, modeled with a read-data register field +
  // sram_sync_read_reg_next).
  if (!(mi.type == 0 || mi.type == 1)) {
    // type 3 is the MIXED sentinel: the read ports disagree, so there is no
    // scalar answer and the per-port `rdport` pins are authoritative. The
    // scanner CARRIES that now (Memory_port_info::rd_sync), but the lowering
    // and the legacy emitter still branch on the cell-global
    // `Memory_info::sync`, so admitting one here would emit a single shape for
    // a memory that needs two. Refused until those are per-port -- fail
    // closed, and the diagnostic names the split so the work can be sized.
    std::string detail;
    if (mi.type == Ntype::Memory_type_mixed) {
      std::string sync_ports;
      std::string async_ports;
      for (const auto& p : mi.ports) {
        if (!p.rdport) {
          continue;
        }
        auto& dst = p.rd_sync ? sync_ports : async_ports;
        dst += (dst.empty() ? "" : ",") + std::to_string(p.port_id);
      }
      detail = ". Read ports disagree on timing: sync {" + sync_ports + "}, async {" + async_ports
               + "}. The per-port record is present; the lowering is not yet per-port.";
    }
    fatal(ctx, memory_policy_summary(mi) + ". pass.lean memory supports async (type 0) and sync-read (type 1) only" + detail);
  }
  // ordering="none" (decision #8): an undefined read-during-write window is
  // not a value the certificate may pick. The lowering gives each affected
  // read a FREE INPUT and takes the undefined bits from it, so the certificate
  // covers every legal answer, as pass/lec's don't-care does.
  mi.undef_rows.assign(mi.read_ports.size(), std::vector<bool>(mi.write_ports.size(), false));
  if (mi.undef) {
    if (!undef_seen) {
      fatal(ctx, memory_policy_summary(mi) + ". the `undef` matrix (ordering=\"none\") is not a constant.");
    }
    const auto n_rd = mi.read_ports.size();
    const auto n_wr = mi.write_ports.size();
    if (static_cast<uint64_t>(n_rd) * static_cast<uint64_t>(n_wr) > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
      fatal(ctx, memory_policy_summary(mi) + ". the `undef` matrix overflows the bit position `Dlop::bit_test` accepts.");
    }
    for (size_t r = 0; r < n_rd; ++r) {
      // Row r, write w is bit r * n_wr + w (graph_util::Memory_forwarding_row).
      const livehd::graph_util::Memory_forwarding_row row(undef_const, static_cast<int>(n_wr), static_cast<int>(r));
      for (size_t w = 0; w < n_wr; ++w) {
        if (row.unknown(static_cast<int>(w))) {
          fatal(ctx, memory_policy_summary(mi) + ". the `undef` matrix has an unknown cell.");
        }
        mi.undef_rows[r][w] = row.selects(static_cast<int>(w));
      }
    }
  }
  // Shape the forwarding matrix into PER-READ ROWS, now that both port counts
  // are known.  This is where the i64 window used to refuse the design: a
  // memory with 128 write ports and 2 read ports needs a 256-bit matrix, and
  // `Dlop::bit_test` reads it exactly at any width.
  {
    const auto n_rd = mi.read_ports.size();
    const auto n_wr = mi.write_ports.size();
    mi.fwd_rows.assign(n_rd, std::vector<bool>(n_wr, false));
    if (fwd_seen) {
      // THE GUARD STAYS.  It used to keep `>> idx` inside the i64 window; the
      // position now indexes a bit of an arbitrary-width constant, and
      // `bit_test` takes an `int`, so the same guard keeps the product of two
      // port counts from overflowing it.  Refusing beats wrapping.
      const auto cells = static_cast<uint64_t>(n_rd) * static_cast<uint64_t>(n_wr);
      if (cells > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
        fatal(ctx, memory_policy_summary(mi) + ". the `fwd` matrix needs " + std::to_string(cells)
                       + " bits (reads x writes), which overflows the bit position `Dlop::bit_test` accepts.");
      }
      for (size_t r = 0; r < n_rd; ++r) {
        const livehd::graph_util::Memory_forwarding_row row(fwd_const, static_cast<int>(n_wr), static_cast<int>(r));
        for (size_t w = 0; w < n_wr; ++w) {
          // An UNKNOWN cell is not a policy.  Reading it as 0 would export a
          // read-first proof about a window the design leaves undetermined, so
          // it joins the non-constant case and is refused where observable.
          if (row.unknown(static_cast<int>(w))) {
            mi.fwd_known = false;
          }
          mi.fwd_rows[r][w] = row.selects(static_cast<int>(w));
        }
      }
    }
    // A cell with a bulk `update` reads its COMMITTED contents: cgen builds the
    // forwarding chain only when there is no `update`, and pass/lec forces
    // `fwd` to 0 for such a cell (encode.cpp, "fwd is forced 0 for
    // whole-arrays"). Clear the rows so the lowering forwards nothing.
    if (!mi.update_pin.is_invalid()) {
      mi.fwd_rows.assign(n_rd, std::vector<bool>(n_wr, false));
      mi.fwd_known = true;
    }
  }

  // The read-during-write policy is only OBSERVABLE when some read can collide
  // with some write.  Where it is observable it must be known exactly: guessing
  // read-first would export a proof about a different design.
  if (!mi.read_ports.empty() && !mi.write_ports.empty()) {
    if (!mi.fwd_known) {
      fatal(ctx,
            memory_policy_summary(mi)
                + ". the `fwd` read-during-write matrix is not a readable constant (non-constant driver, or an unknown "
                  "cell), and this memory has both read and write ports, so the policy is observable. Refusing rather "
                  "than assuming read-first.");
    }
  }
  // Fold the cell-global `type` into the per-port record, then summarize.
  //
  // The two encodings coexist: a graph written before `rdport` was widened
  // says `type == 1` with every read port pinned to 1, and the widened reader
  // says 2 on the sync ports. A port is synchronous under EITHER. For a mixed
  // cell `type` has no scalar answer, so only the pins speak.
  const bool cell_sync = (mi.type == Ntype::Memory_type_sync);
  for (auto& p : mi.ports) {
    if (p.rdport && cell_sync) {
      p.rd_sync = true;
    }
  }
  mi.sync = cell_sync;
  // No `Memory_type_mixed` arm, and that is deliberate. The refusal above is
  // `[[noreturn]]`, so a mixed cell never reaches this line; a branch here
  // would be dead code that reads as though `Memory_info::sync` carried a
  // mixed meaning. When the lowering becomes per-port the refusal is what
  // moves, and the per-port `rd_sync` record -- already filled from the pins
  // above -- is what replaces this scalar.

  return mi;
}

const Memory_info& memory_info_for(const LeanCtx& ctx, const Node& node) {
  auto it = ctx.memory_info.find(node_id(node));
  if (it == ctx.memory_info.end()) {
    throw Emit_error("internal: memory node n_" + std::to_string(node_id(node)) + " has no Memory_info.");
  }
  return it->second;
}

size_t memory_read_ordinal(const Memory_info& mi, size_t port_idx) {
  for (size_t k = 0; k < mi.read_ports.size(); ++k) {
    if (mi.read_ports[k] == port_idx) {
      return k;
    }
  }
  return 0;
}

bool memory_fwd_bit(const Memory_info& mi, size_t r_ord, size_t w_ord) {
  // THE GUARD STAYS, in the form the representation now needs.  It used to keep
  // `>> idx` inside the i64 window; the rows are arbitrary width, so it now
  // keeps an out-of-range ordinal from indexing past a row.  Out of range reads
  // as read-first, which is the conservative answer: it never invents a forward
  // that the design does not ask for.
  if (r_ord >= mi.fwd_rows.size() || w_ord >= mi.fwd_rows[r_ord].size()) {
    return false;
  }
  return mi.fwd_rows[r_ord][w_ord];
}
}  // namespace lean_pass
