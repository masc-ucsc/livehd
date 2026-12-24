// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "cell.hpp"

#include "attrs.hpp"
#include "hhds/attrs/name.hpp"
#include "hhds/attrs/srcid.hpp"
#include "iassert.hpp"

namespace {
// Pre-register every LiveHD attribute tag at static-init.
//
// The tag list is LIVEHD_FOR_EACH_ATTR_TAG (graph/attrs.hpp): this block and
// graph/attr_carry.hpp both expand it, so a tag added there is registered here
// AND considered by every graph->graph rebuild (legalize, flatten, inline_sub,
// occurrence materialize); tags such as physical routes explicitly invalidate
// through carry_on_rebuild rather than copying stale geometry. The HHDS
// attribute registry is not thread-safe on first-touch (two threads
// racing to register the same tag both find the registry empty and try
// to insert). Pre-registering before main() keeps the lazy attr() path
// on the early-return branch. Resolve the cached slots too. Registration
// alone leaves a function-local static in attr_tag_slot uninitialized.
// A forked LEC worker can otherwise wait forever on a C++ initialization
// lock held at fork by a thread that only exists in the parent.
template <typename Tag>
void register_graph_attr(std::string_view name) {
  hhds::register_attr_tag<Tag>(name);
  (void)hhds::attr_tag_slot<Tag>();
}

struct Livehd_attr_init {
  Livehd_attr_init() {
    register_graph_attr<hhds::attrs::name_t>("hhds::attrs::name");
    (void)hhds::attr_tag_slot<hhds::attrs::srcid_t>();  // self-registering
#define LIVEHD_REGISTER_ATTR_TAG(tag) register_graph_attr<livehd::attrs::tag##_t>("livehd::attrs::" #tag);
    LIVEHD_FOR_EACH_ATTR_TAG(LIVEHD_REGISTER_ATTR_TAG)
#undef LIVEHD_REGISTER_ATTR_TAG
  }
};
[[maybe_unused]] const Livehd_attr_init livehd_attr_init_{};
}  // namespace

Ntype::_init Ntype::_static_initializer;

Ntype::_init::_init() {
  // Dense: every value in [1, Last_invalid) is a real op. Starting at 1 skips
  // Ntype_op::Invalid (== 0).
  for (uint8_t op = 1; op < static_cast<uint8_t>(Ntype_op::Last_invalid); ++op) {
    for (auto& e : sink_name2pid) {
      e[op] = hhds::Port_invalid;
    }

    for (auto& e : sink_pid2name) {
      e[op] = "invalid";
    }

    int n_sinks = 0;
    for (hhds::Port_id pid = 0; pid < Ntype::Memory_port_stride; ++pid) {
      auto pin_name = Ntype::get_sink_name_slow(static_cast<Ntype_op>(op), pid);
      if (pin_name.empty() || pin_name == "invalid") {
        continue;
      }

      ++n_sinks;

      sink_pid2name[pid][op] = pin_name;

      auto [it, inserted] = name2pid[op].emplace(pin_name, pid);
      if (!inserted) {
        I(it->second == pid);  // a name has one PID within its cell type
      }

      if (static_cast<Ntype_op>(op) != Ntype_op::Memory && is_unlimited_sink(static_cast<Ntype_op>(op)) && pid >= 10) {
        continue;
      }

      // First-claim-wins on the per-op first-char slot: two sink names of the
      // same op may share a leading char (Flop posclk/pipe_min/pipe_max all
      // start with 'p'); the later pins resolve through get_sink_pid's slow
      // path (the cell type's name2pid map) instead of this table.
      if (sink_name2pid[pin_name[0]][op] == hhds::Port_invalid) {
        sink_name2pid[pin_name[0]][op] = pid;
      }
      assert(pid == Ntype::get_sink_pid(static_cast<Ntype_op>(op), pin_name));
      assert(pin_name == Ntype::get_sink_name(static_cast<Ntype_op>(op), pid));
    }

    if (n_sinks == 1) {
      ntype2single_input[op] = true;
      I(sink_pid2name[0][op] != "invalid");
    } else {
      ntype2single_input[op] = false;
    }

    // special sink case
    sink_name2pid['$'][static_cast<int>(Ntype_op::Sub)] = 0;

    hhds::Port_id pid;
    (void)pid;
    // Check that common case is fine

    // First-char slot invariant. Multi-driver sinks rename a/b -> "as"/"bs"
    // (see get_sink_name_slow) but their leading char is still 'a'/'b', so the
    // pid stays 0/1 here and the get_sink_pid fast path is unaffected.
    pid = sink_name2pid['a'][op];
    assert(pid == hhds::Port_invalid || pid == 0);

    pid = sink_name2pid['b'][op];
    assert(pid == hhds::Port_invalid || pid == 1);

    pid = sink_name2pid['c'][op];
    assert(pid == hhds::Port_invalid || pid == 2);

    pid = sink_name2pid['d'][op];
    assert(pid == hhds::Port_invalid || pid == 3);

    pid = sink_name2pid['e'][op];
    assert(pid == hhds::Port_invalid || pid == 4);

    pid = sink_name2pid['f'][op];
    assert(pid == hhds::Port_invalid || pid == 5);
  }

  // cell_name_sv is sized Last_invalid + 1, so its TAIL slot (and slot 0) still
  // spell the "invalid" placeholder. Only slot 0 may claim that name: letting
  // the tail overwrite it makes Ntype::get_op("invalid") answer `Last_invalid`,
  // an out-of-range op that then indexes one past every Last_invalid-sized pin
  // table in this class.
  for (size_t pos = 0; pos < cell_name_sv.size(); ++pos) {
    if (pos != 0 && cell_name_sv[pos] == "invalid") {
      continue;
    }
    cell_name_map[std::string{cell_name_sv[pos]}] = static_cast<Ntype_op>(pos);
  }
}

constexpr std::string_view Ntype::get_sink_name_slow(Ntype_op op, hhds::Port_id pid) {
  switch (op) {
    case Ntype_op::Invalid: return "invalid"; break;
    case Ntype_op::Sum    :
    case Ntype_op::LT     :
    case Ntype_op::GT:
      // a,b are multi-driver sinks (drivers folded: Sum sums, LT/GT reduce) ->
      // 's'-suffixed names. Keep in sync with Ntype::is_sink_single_driver.
      if (pid == 0) {
        return "as";
      } else if (pid == 1) {
        return "bs";
      }
      return "invalid";
      break;
    case Ntype_op::Mult:
    case Ntype_op::And :
    case Ntype_op::Or  :
    case Ntype_op::Xor :
    case Ntype_op::Ror :
    case Ntype_op::EQ:
      // single multi-driver sink a -> "as".
      if (pid == 0) {
        return "as";
      }
      return "invalid";
      break;
    case Ntype_op::Not:
      if (pid == 0) {
        return "a";
      }
      return "invalid";
      break;
    case Ntype_op::Rxor    :
    case Ntype_op::Popcount:
    case Ntype_op::Sext    :
    case Ntype_op::Div     :
    case Ntype_op::Rem     :
    case Ntype_op::SRA     :
    case Ntype_op::SHL:
      // a,b are single-driver positional operands -> plain names. (SHL no longer
      // folds multiple one-hot shift amounts on b; that runtime form was
      // removed.)
      if (pid == 0) {
        return "a";
      } else if (pid == 1) {
        return "b";
      }
      return "invalid";
      break;
    case Ntype_op::Mux:  // unlimited case: 1,2,3,4,5.... // Y = (pid0 == true) ?
                         // pid2 : pid1
      if (pid == 0) {
        return "s";
      }
      [[fallthrough]];
    case Ntype_op::IO    :
    case Ntype_op::LUT   :  // unlimited case: 1,2,3,4,5....
    case Ntype_op::Sub   :  // unlimited case: 1,2,3,4,5....
    case Ntype_op::Hotmux:  // (control, value) pairs, optional trailing default
    case Ntype_op::Concat:  // unlimited case: INTERLEAVED (value, width) pairs;
                            // lane i at 2i/2i+1
      assert(is_unlimited_sink(op));
      // p0..p15 -- the whole 0..Memory_port_stride-1 range that `sink_pid2name`
      // can hold. It used to stop at p10, leaving 11..15 as "invalid": pid >= 16
      // works (get_sink_name wraps it to "16p0" and get_sink_pid parses the
      // leading digits back), but 11..15 fell into the default and made
      // get_sink_name's `name != "invalid"` assert fire. Reachable today by an
      // 11-arm Mux, and immediately by Concat, whose interleaved (value, width)
      // encoding spends two pids per lane -- so a 6-lane concat lands on 11.
      switch (pid) {
        case 0 : return "p0";
        case 1 : return "p1";
        case 2 : return "p2";
        case 3 : return "p3";
        case 4 : return "p4";
        case 5 : return "p5";
        case 6 : return "p6";
        case 7 : return "p7";
        case 8 : return "p8";
        case 9 : return "p9";
        case 10: return "p10";
        case 11: return "p11";
        case 12: return "p12";
        case 13: return "p13";
        case 14: return "p14";
        case 15:
          return "p15";  // >15 handled by the Memory_port_stride wrap in
                         // get_sink_name
        default: return "invalid";
      }
      return "invalid";
      break;
    case Ntype_op::Memory:
      switch (pid) {
        case 0: return "addr";       // runtime  x n_ports
        case 1: return "bits";       // comptime x 1
        case 2: return "clock_pin";  // runtime  x 1 or n_ports
        case 3: return "din";        // runtime  x n_ports
        case 4: return "enable";     // runtime  x n_ports -- a write: one bit per `wensize` lane; else one condition
        case 5:
          return "fwd";            // comptime x 1 -- per-(READ-port,WRITE-port) forwarding
                                   // MATRIX: bit (r*n_wr + w) set => read port r sees write
                                   // port w's new data on a same-cycle same-address collision
                                   // (r/w = read/write ordinals, n_wr = the cell's TOTAL
                                   // write-port count). A zero row => that read returns the
                                   // committed contents. A 1-read-port memory encodes
                                   // bit-identically to the old per-write-port mask. Built
                                   // from the Pyrope `ordering` attr: "program" => row r is
                                   // the PREFIX of writes preceding read r in program order;
                                   // "fwd" => all ones; "none" => all zeros. A clockless
                                   // array (type 2) is always "program": a zero row reads the
                                   // cycle's BASE contents (`update` when driven, else
                                   // `initial`), not committed state (it has none).
        case 6: return "posclk";   // comptime x 1
        case 7: return "type";     // comptime x 1 (0:async, 1:sync: 2:array)
        case 8: return "wensize";  // comptime x 1  -- number of Write Enable bits
        case 9: return "size";     // comptime x 1
        case 10:
          return "rdport";  // comptime x n_ports: 0 wr, 1 async rd, 2 sync rd
                            // (see Ntype::Memory_rdport_*; widened from a
                            // boolean so read timing is per PORT, because
                            // the cell-global `type` cannot express a mix)
        case 11:
          // A string command (hlop::memory_image) instead denotes a startup
          // file preload and externally initialized state, NEVER reset bits.
          return "initial";  // comptime x 1 -- contents (entry 0 in the low `bits`,
                             // row-major); a reg array with a bound reset restores
                             // it in ONE cycle through the `reset` pin (14) below
                             // (tolg). For a WHOLE-ARRAY cell (the `update` pin is
                             // driven) `initial` is RUNTIME-capable and carries the
                             // reset-value bus (entry 0 in the low `bits`).
        // Whole-array pins (cell has these driven => one `update`/`read_all` bus
        // instead of N per-entry ports).
        case 12:
          return "update";  // runtime  x 1 -- whole-array next-state bus (size*bits,
                            // entry 0 low)
        case 13:
          return "update_enable";  // runtime  x 1 -- optional bulk-update enable
                                   // (absent => always-on)
        case 14:
          return "reset";  // runtime  x 1 -- 1-bit reset condition (active high;
                           // tolg pre-inverts negreset)
        case 15:
          return "undef";  // comptime x 1 -- per-(READ-port,WRITE-port) UNDEFINED
                           // matrix, bit-identical layout to `fwd`: bit (r*n_wr + w)
                           // set => read port r's data is UNDEFINED (x) when write
                           // port w collides (same address, enabled) in the same
                           // cycle. `fwd` and `undef` are MUTUALLY EXCLUSIVE per
                           // (r,w): fwd says "see the NEW data", undef says "see
                           // nothing definite", both clear says "see the COMMITTED
                           // data". That third state is why this pin exists -- a
                           // zero `fwd` row alone cannot tell "defined old" from
                           // "undefined", which is yosys $mem_v2's
                           // RD_TRANSPARENCY_MASK / RD_COLLISION_X_MASK pair. Built
                           // from the Pyrope `ordering` attr: "none" => every USER
                           // write column set (restore/reset ports never, exactly
                           // like `fwd`); "program"/"fwd"/"old" => all zeros.
                           // Consumers: cgen passes it as the wrapper's UNDEF
                           // parameter (x on collision); the cvc5 lec encoder turns
                           // it into a read-dout X bit-plane so the miter treats the
                           // window as don't-care; every bit-blasting consumer
                           // (pass.abc, cgen_sim) may REFINE it to any concrete
                           // value.
        default: return "invalid";
      }
      break;
    case Ntype_op::Flop:
      switch (pid) {
        case 0 : return "async";
        case 1 : return "initial";  // reset value
        case 2 : return "clock_pin";
        case 3 : return "din";
        case 4 : return "enable";
        case 5 : return "negreset";
        case 6 : return "posclk";
        case 7 : return "reset_pin";
        // Pipeline depth range (comptime const pins). Unset =>
        // depth 1 / don't check (today's behavior bit-for-bit). One Flop
        // cell models the whole N-deep shift register — depth is a cell
        // PARAMETER, never replicated cells. min==max==d => fixed depth-d;
        // min<max => the tool owns the choice within the range (cgen
        // realizes `pipe_min` stages; LG pass1 narrows by sigma; slop
        // re-rolls per seed). Both names share posclk's leading 'p' — the
        // get_sink_pid slow path resolves them via the global name table.
        case 8 : return "pipe_min";  // comptime x 1
        case 9 : return "pipe_max";  // comptime x 1
        default: return "invalid";
      }
      break;
    case Ntype_op::Latch:
      // Pin ids are deliberately IDENTICAL to Flop's: a latch is
      // modelled as a flop-with-enable that commits at the CLOSING edge of its
      // transparent window, so every consumer that already resolves a flop's
      // control pins by name resolves a latch's the same way and the shared
      // commit-class analysis needs no per-op special case. `pipe_min`/
      // `pipe_max` are deliberately absent: a latch has no pipeline depth.
      //
      // `posclk` ON A LATCH IS THE ENABLE POLARITY, NOT A CLOCK. A latch has an
      // `enable` signal and the only question is
      // whether it is active HIGH or active LOW:
      //     unset / true  -> enable is active HIGH: transparent while enable==1,
      //                      so it COMMITS on that net's FALL
      //     known-false   -> enable is active LOW:  transparent while enable==0,
      //                      so it COMMITS on that net's RISE
      // The name is inherited from Flop (where pid 6 genuinely means posedge)
      // and is admittedly a poor fit here; it is kept ANYWAY because
      // find_sink_pin() returns invalid SILENTLY for an unknown pin name, so a
      // rename that missed one call site would silently drop the polarity —
      // precisely the double-negation miscompile class this task exists to
      // prevent. Pyrope source may spell the attribute `enable_high`, which
      // reads correctly and maps here.
      //
      // NOTE there is no separate "gate net" pin: the gate IS the enable
      // driver, so the commit class reads (enable net, edge-from-posclk). A
      // second polarity/identity source would recreate the very disagreement
      // the ruling above collapses. `clock_pin` is reserved (see below) but
      // tolg still REFUSES it on a latch — no consumer gives it meaning yet.
      switch (pid) {
        case 0: return "async";    // reserved for M7 (async set/reset latches)
        case 1: return "initial";  // reset / power-on value
        case 2:
          return "clock_pin";  // reserved; NOT the gate (the enable is)
        // No 1 to keep din at pos 3 (a,b,c)
        case 3 : return "din";
        case 4 : return "enable";
        case 5 : return "negreset";   // reserved for M7
        case 6 : return "posclk";     // ENABLE POLARITY — see the note above
        case 7 : return "reset_pin";  // reserved for M7
        default: return "invalid";
      }
      break;
    case Ntype_op::Fflop:  // Fluid flop: ONE fflop.v (graph/fflop.hpp)
      // Drivers: q (pid 0), qValid (pid 1), dinRetry (pid 2). The names that
      // start with a..f sit at pid = letter - 'a' (get_sink_pid's fast path).
      switch (pid) {
        case 0 : return "valid";      // dinValid
        case 2 : return "clock_pin";  // posedge clock
        case 3 : return "din";        // payload in
        case 5 : return "flush";      // fflop.v clear: empties both entries, never retries
        case 6 : return "stop";       // qRetry: the token out is retried
        case 7 : return "reset_pin";  // synchronous reset (also retries the producer)
        default: return "invalid";
      }
      break;
    case Ntype_op::Get_mask:
      switch (pid) {
        case 0 : return "a";   // input net to get bits
        case 2 : return "lo";  // inclusive bit position
        case 3 : return "hi";  // exclusive bit position
        default: return "invalid";
      }
      break;
    case Ntype_op::Set_mask:
      switch (pid) {
        case 0 : return "a";   // input net to set bits
        case 2 : return "lo";  // inclusive bit position
        case 3 : return "hi";  // exclusive bit position
        case 4 : return "value";
        default: return "invalid";
      }
      break;
    case Ntype_op::Clock_cell:
      // The ONE recognized clock operator. Pin ids follow the
      // Flop/Latch/Memory convention where it exists -- `clk_ref` at 2 like
      // `clock_pin`, `en` at 4 like `enable` -- because get_sink_pid's fast path
      // derives the pid from the leading char for 'a'..'f' (pid == c - 'a') and
      // resolves an unknown name to invalid SILENTLY. A pin whose name and slot
      // disagree there is not a compile error, it is a dropped connection.
      //
      // `div`/`invert` are COMPTIME: like Flop's `posclk` and Memory's `bits`
      // they are ordinary sink pins that must be driven by an Nconst. Unset
      // means the identity default (div=1, invert=false). Either runtime
      // enable defaults to one. Only the optional term may be bypassed.
      switch (pid) {
        case 2 : return "clk_ref";  // runtime  x 1 -- the reference clock
        case 3 : return "div";      // comptime x 1 -- 2^N divide; v1 refuses != 1
        case 4 : return "en";       // runtime  x 1 -- sampled AT clk_ref's active edge
        case 6 : return "invert";   // comptime x 1 -- output is the opposite edge
        case clock_gate_optional_enable_pid: return "clock_gate_optional_enable";  // sampled with en, absent means one
        default: return "invalid";
      }
      break;
    case Ntype_op::AttrSet:
      switch (pid) {
        case 0 : return "parent";
        case 4 : return "value";
        case 5 : return "field";
        default: return "invalid";
      }
      break;
    // Unused op indices (gaps in the sparse encoding) fall through here
    // silently. The init loop in _init treats "invalid" as "skip this slot".
    default: return "invalid";
  }

  return "invalid";
}
