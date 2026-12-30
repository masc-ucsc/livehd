# inou/slang — direct SystemVerilog → LNAST reader

The direct `--reader slang` front-end: slang v12.2 elaborates SystemVerilog and
`Slang_context` lowers the AST straight to LNAST, one Lnast per module in the
extracted unit form (`top -> [io, stmts]`, `lambda_kind="mod"`, exact Verilog
module names) so the standard upass pipeline (SSA → io_meta → tolg) compiles
it like any Pyrope unit. This is the default SystemVerilog reader and supports
compilation and synthesis as well as `ln:`/`lnast-dump:` inspection. Use
an explicit `lhd compile --reader yosys ... --emit-dir lg:comparison/`
for importer debugging. Compare those graphs against a native Slang `lhd lec`
run; Yosys is an additional cross-check, not a substitute for native coverage.

Packed locals, forward wire accumulators and scalar combinational outputs
start with a destination-typed `0b?` fill when they need an unknown seed.
A signed local keeps its declared range through partial writes. For
example, an undriven `logic signed [88:0]` output gets 89 unknown digits.
The Pyrope writer also uses the short spelling for an exact-width fill
inside a typed mux arm, including one reached through an inlined temporary.
An unsigned literal with fewer unknown digits than its destination still
has known high zeros and keeps those digits on re-emission.

Clocked blocking assignments keep a process-local current value: later
statements see earlier writes, and the process commits the final value to its
registers. Integral-element unpacked arrays use a current array snapshot while
their persistent storage retains its identity and old-value reads in other
processes. Blocking arrays kept as a memory require a single writer;
struct-element ones still diagnose. Loop counters used only inside canonical `for` loops remain mutable
elaboration controls, including module-scope integers beneath runtime enables.
The unroller writes back their terminal value; counters observed outside their
loops retain normal state analysis. Actual conditional data writes still infer
latches. Memory write ports retain
the clock of their owning process. Mixed write-edge polarities are represented
with the Memory IR's mixed-edge marker and diagnosed; formal refuses that
unsupported schedule by name rather than silently collapsing its edges.

Pyrope-only emission preserves integer and string module parameters as generic
defaults (`pub mod core<N=8, MODE="fast">...`). Each Slang-elaborated
specialization carries its bound values, including instance overrides; localparams
remain body constants. These are parameters of the emitted, elaborated body:
port widths, generate branches, and other structural choices have already been
resolved by Slang. To change those choices, re-elaborate the Verilog configuration.

Two limitations of that header are real and currently unchecked:

* **Only a parameter that still appears SYMBOLICALLY in the emitted body is
  honoured on override.** A parameter that reached an elaboration-time decision
  is baked in: `assign y = (N == 2) ? a + 1 : a + 2` emits the taken arm
  unconditionally, yet the header still advertises `<N=2>`, so a Pyrope-side
  `core<N=3>(...)` compiles and produces DIFFERENT hardware than the Verilog with
  the same override (it LECs REFUTED, with no diagnostic). Every string parameter
  is in this class — Slang consumes string expressions during elaboration.
  A parameter used only in arithmetic (`assign y = a + N`) does round-trip
  correctly, and that is what `lhd/tests/slang_param_provenance_test.sh` covers.
* **Recompiling the emitted Pyrope renames every parameterized module.** A
  generic header makes the re-read unit a deferred TEMPLATE, so each call site
  mints a specialization clone named `subm__u1_u8_N_3_h007714d1`. Direct
  `verilog:` -> `lg:` is unaffected, but on the `verilog:` -> `pyrope:` -> `lg:`
  leg `canonical_entity_name` cannot undo the mangling, so cross-frontend def
  pairing dies (measured on a two-instance hierarchy: `2 ref-only def(s)`,
  `registers ref 0/2 paired`, verdict `DIFFERENCES present` on an equivalent
  design) and hierarchical LEC degrades to one flat whole-design proof.
  The fix is to give an IDENTITY specialization — every generic bound to its own
  declaration default, no injected port type, no var-arg — the module's own name,
  which is the rule `specialize_top_defaults` already applies to a generic top:
  one parameter value-set means one LGraph, and it is the module. Doing that at
  a call site additionally requires the emitted instance call to resolve to the
  CONCRETE twin rather than the template; naming the clone after the template
  without that makes `lookup_callee` return the template again, which
  re-specializes the same statement forever (observed as a stack overflow in
  `hhds::Source_locator::find_file`, via the scratch-locator `base_` chain the
  loop grows).

## Constructs that look like state but are not (or the reverse)

- **Run-time severity tasks.** `$info`/`$warning`/`$error`/`$fatal` inside a process drive no
  hardware, exactly like `$display`; they are ignored with one `severity-task-ignored`
  warning per call instead of failing the design (FlooNoC carries a `$warning` in an `always`
  outside `TARGET_SYNTHESIS`). The elaboration forms in a module or generate scope are slang's
  own diagnostics (`InfoTask`, ...) and are unchanged: a taken `$error` still fails.
- **Nonblocking assignments in a level-sensitive `always @(*)`.** The Migen/LiteX style
  `x <= 0; if (c) x <= y;` assigns on every path, so `x` is combinational, as in yosys: a
  latch comes from an incomplete path, not from the `<=` spelling. Such a variable is plain
  logic when the block writes it only with `<=` on every path and never reads it back (a
  nonblocking read of the old value and the settled value would differ). An incomplete path,
  a mixed `=`/`<=` writer, a read-back and `always_latch` keep the latch classification (the
  prim_clk_gate idiom `always @(clk or ...) if (!clk) en_latch <= ...`). Chains of
  degenerate latches used to trip the latch contract (rule C) on LiteX output.
- **High impedance and shared nets** (`slang_release.{hpp,cpp}`). LiveHD has no Z and a net has one driver, so the
  reader resolves both into ordinary logic. An analysis per module body (`release_info`) finds the symbols that can hold a
  released bit and the nets that several writers define.
  - A symbol that can release gets a companion of the same width, its **drive**: 0 where the bit is released, and the
    value is `?` there. The companion exists only where something needs it: an output port, a shared net, or a test for z
    (`=== 'z`, a `casez`/`casex` selector). A comparison with 0 and 1 digits reads the drive of a net, but does not give a
    register a companion. The drive follows names, selects, concatenations, `?:`, casts, functions, variables, latches
    and registers; every other operator drives its whole result.
  - A memory (an unpacked array that clocked processes write, and nothing else) stores a released bit as `?` and always
    drives what it reads. One that a latch writes is one flat latch, which has a companion. One with several kinds of
    driver is refused when something needs its drive (`unsupported-release-storage`).
  - A net with several writers is an LNAST wire defined once, from the value `v` and the drive `d` of all of them:
    `h1 = |(d & v)`, `h0 = |(d & ~v)`, and `h1 ^ (~(h1 ^ h0) & ?)` for a `wire`. A released or conflicting bit that is read
    is `?`. `wand`, `wor`, `tri0`, `tri1`, pulls, supplies and drive strengths have their own form
    (`resolve_writers`). Writers with one enable each keep one enable. Complementary enables, and enables `sel == K` that
    cover every value of a selector of up to 10 bits, always leave one writer: the net is a mux and needs no drive.
  - Writers that all always drive the same bit warn with `overlapping-packed-drivers`; the bit is `?` where they differ.
  - An output that can release gets the output `q__drive`, and an input that the module tests for z the input `a__drive`. A
    port attribute (`drive`) records the pair, and cgen prints the pair of a module that nothing instantiates as one port
    with a z. The ports depend only on the module's own body.
  - A pull on a child's input (`pullup`, `tri0`, `tri1`) is one more writer of the parent's net, so every reader of the net
    sees it. A child's output does not tell the parent about a pull, a weak writer or a wired net type behind it, or that
    the child reads the output back. Sharing the net of such an output is an error.
  - A release can get lost in a form that the drive does not follow. The reader tracks it per bit, and a module reports it
    to its parent. It is the error `unsupported-release-form` only where it reaches something that needs the drive: a
    test for z, a shared net or an output of the top. When a register behind a port hid it, the bit is `?` and always
    drives, and the message is the warning `release-storage`. A wildcard comparison that does not learn of a release
    takes the bit as unknown instead of a match: the warning `release-wildcard`, also for a child's input without a
    connection.
  - A pin of the top is two-state for everything but a test for z. So the data of a tested bus is ordinary data elsewhere.
  - What the reader does not support is an error, never a lost writer: `unsupported-shared-net` (a black box, a Liberty
    cell, an interface signal, a run-time selected target, a second process that writes the same variable, a driven input
    port, an output that hides a pull as above), `unsupported-trireg`, `unsupported-nettype`, `unsupported-release-form`
    (also for a process that reads bits of a releasing variable that another process writes),
    `unsupported-release-storage` (a clock or reset that can release, or a register that the reader splits or packs) and
    `unsupported-release-interface`.
  - A bit that nothing drives reads as `?`, also on an output. Only a wildcard (`casez`), a test for z, a pull or another
    writer sees it as released. A child output that only copies an undriven net counts as undriven, and one that mixes it
    with other values is an error where the parent needs to know. The power-on value of a register keeps no z: `initial-ignored` warns.
  - A condition that depends on a released or conflicting bit is unknown, and either arm is correct: `if (!n)` can take the
    first arm where a Verilog simulator takes the `else`.
- **`inout`** is refused with `unsupported-inout-port` by default. Two options lower it:
  - `--set compile.slang.inout_pair=true` splits `inout p` into the output pair `p`/`p__drive`, what the module drives, and
    the input pair `p__in`/`p__in__drive`, what every other writer of the net drives. Inside, `p` is a shared net with one
    more writer. The parent gives each instance the resolution of the other writers. A pin of the top module has no
    `p__in__drive`: it counts as driven when no writer inside does. A pull or a weak writer does not cross the port. An
    instance that only reads its inout also takes an input of the module around it.
  - `--set compile.slang.inout_as_driven=true` lowers the port as the direction its module uses: an OUTPUT when the module
    (or a child instance wired to the port) drives it and an INPUT when it only reads it. A `1'bz` drive is a don't-care,
    so a read of the port sees what the module drives and the external value is not modeled. A Lattice `TRELLIS_IO`
    (`assign B = T ? 1'bz : I; assign O = B;`) becomes an output `B` carrying `I`, and the bus it drives is an output of
    the parent. Such a port cannot share its net with another writer.
- **A complete `case`/`casez`/`casex` without `default`.** When the constant items cover
  every 2-state selector value the missing default is unreachable, so an `always @(*)` that
  assigns in every arm is combinational (the arms get a don't-care else), not a latch.
  Coverage is a cube-cover (tautology) check over the items, any selector width: a plain
  `case` item is a point, `casez` z bits, `casex` x/z bits and the x/z bits of a `case (...) inside` item are wildcards, a
  `casez` item with an x bit covers nothing, a plain item with x/z bits keeps the case incomplete
  (`case_is_exhaustive`, shared by the latch analysis). The mascrtl FPU's leading-one
  encoders (`fp_lead0.v`, 30- and 34-bit `casez`) were latches before.
- **`const` variables.** `package p; const T K = 2'b10; endpackage` is a variable
  to slang, not an elaboration constant, and nothing drives it inside a module. A package,
  compilation-unit or module scope `const` variable whose integral initializer folds (literals,
  parameters, other such constants, recursively: `const T B = {K, 2'b01};`) reads as that
  value, both in tier-1 folds (case items such as `{2'b10, FP_ROUND_ZERO}`, function
  arguments; `bind_const_variables` binds the ones a module reads as EvalContext locals once
  per module) and in structural reads. A package/unit one that does not fold (an unpacked
  table, a constant function that reads another const, which slang's evaluator refuses) is the
  error `package-const-not-folded`. Before, every read was `?`: a silent miscompile that LEC
  of the Verilog against Pyrope regenerated from it cannot see (both come through the reader);
  `tests/const_var_casez_oracle.sh` checks known outputs with `lhd sim` instead.
- **Case items with x and z digits.** One builder (`bit_pattern`) turns a constant item and the kind of comparison into a
  mask and a value of any width, for `case`, `casez`, `casex`, `case (...) inside`, `inside` and `==?`. A plain `case` item with
  an x or z digit never matches a two-state selector (`case-xz-item` warns). A `casez` item with an x digit never
  matches either: its arm condition is a Bool false and `casez-x-item` warns. An item whose wildcard bits are not a constant
  expression (`{1'b?, sig}`) is the error `casez-nonconst-wildcard` (a plain `==` would
  compare against `?`).
- **Wildcard case items wider than 64 bits** lower like narrow ones (a masked compare with
  wide literals); they used to be refused as `wide-wildcard-case`.

## Passing raw slang driver args (`-- ...`)

Everything after a `--` on the `lhd` command line rides straight to the slang
driver, so the standard slang options work — in particular `-F`/`-f` command
files (verilog file lists):

```
lhd compile --reader slang --top gcd -- -F ../simplechisel/build_gcd/filelist.f
```

The sources may come entirely from the file list, so a positional
`verilog:`/`*.v` input is optional in that case (`files` and the raw flags are
both accepted; at least one must supply sources). lhd hands the args to
`inou.slang` as the `slang_flags` label (`\x1f`-separated so shell tokens like
`+incdir+a,b` survive). An existing `+incdir+PATH` directory is treated literally,
including `+` characters in Bazel canonical repository names. Otherwise the
standard `+incdir+dir1+dir2` list syntax applies; `-I PATH` is unambiguous. The vendor flags `-sverilog`
and `-warn=..`/`+warn=..`/`+warn+..`/`-error=..`/`+error=..`/`+error+..` (VCS/Xcelium filelists) are ignored,
on the raw args and inside a command file, by both the `slang` and the `yosys` readers. Any other unknown flag
is still an error; drop it with slang's own `--cmd-ignore <flag>,<N>` (`packages/slang.patch` makes a `+flag`
entry also match `+flag=value`). Covered by `tests/slang_filelist.sh`
(`bazel test --config=frontend //inou/slang:slang_filelist`).

Fixed unpacked structs with integral leaves lower to a deterministic bitstream
layout (declaration order, most significant field first). Nested structs, fixed
arrays inside them, whole copies, field writes, and typed module connections
share that layout. Dynamic array selectors retain bounds checks and signed
fields retain their signed interpretation. Dynamic containers and non-hardware
leaves such as strings still require a diagnostic.

`--ignore-unknown-modules` retains missing definitions as typed, opaque graph
interfaces using the existing port-direction inference. The interface is the
union of every instance's connected ports at the widest connected width; a port
inferred as both input and output, or a lone connected output on one instance
while another connects more, is rejected. This does **not** infer memory behavior from SRAM
names: include the behavioral SRAM `.v` models in the file list to obtain
LGraph `Memory` nodes. A Liberty-only macro remains an opaque physical cell.

## File map (CIRCT ImportVerilog-shaped split)

| file | concern |
|---|---|
| `inou_slang.cpp` | EPRP entry (`inou.slang` / `inou.verilog`), per-file driver loop, options |
| `slang_driver.cpp` | embedded slang v12.2 driver; diagnostics → `diag::Sink` |
| `slang_context.{hpp,cpp}` | the one `Slang_context` class: naming, const-eval tiers, bool/int kind discipline, provenance, diags |
| `slang_structure.cpp` | modules, ports/io, process classification (comb/ff/async-reset), dataflow-ordered driver emission, instances, generate |
| `slang_stmt.cpp` | statements: if, case→`if`/`unique_if`, capped slang-side loop unrolling |
| `slang_expr.cpp` | rvalue expressions; reductions expanded inline; selects via shift+const-mask |
| `slang_lvalue.cpp` | assignment targets: vars, packed selects (half-open `set_mask` endpoints, clipped to the selected container), concat split, memory element writes |
| `slang_release.{hpp,cpp}` | high impedance and shared nets: the analysis of a module body, drives, net resolution, `inout` pairs |
| `slang_types.cpp` | type info + the single materialize-conversion seam (`trunc_to`/`fit_wrap`/`to_pattern`) |
| `slang_location.hpp` | slang SourceRange → diag span + hhds SourceId minting |
| `slang_diag.hpp` | slang DiagnosticClient → LiveHD diag sink |

Key invariants the lowering maintains:

- every lowered value sits in the integer range of its slang type; width/sign
  changes go through `materialize_conversion` only;
- comparison/logical results are LNAST **bool**; anything reaching an integer
  context materializes to 0/1 (`to_int_value`) — and single-bit `get_mask` is
  never used for value extraction (Dlop's `x#[i]` is a −1/0 boolean);
- drivers (assigns/processes/instances) emit in dataflow dependency order so
  wire reads are plain; combinational cycles fall back to settled reads
  (`delay_assign +1`, LNAST-tier only);
- registers are `declare(…,'reg')` hoisted to module start (an `output reg`'s
  q pin IS the output); non-`clk/clock` or negedge clocks ride per-reg
  `clock_pin`/`posclk` attrs; extracted async-reset rungs become
  `initial`/`reset_pin`/`sync`/`negreset` attrs. Constant reset assignments to
  concatenations split recursively by destination width and signedness;
  packed slices use the same offsets as ordinary writes. Within a reset arm,
  constant nonblocking writes to a packed register take effect in source order.
  For example, `q <= '0; q.mode <= 2'b11;` sets only the mode bits and clears
  the rest. The reader folds the final bits into one reset value. Slices from
  separate processes still need disjoint ownership and a common reset control
  to share a register. Synchronous constant
  reset conditionals also preserve these attributes when several independent
  nonblocking conditionals share one clocked block. Their original guards stay
  in the data logic; blocks with overlapping destinations or blocking writes
  retain ordinary procedural lowering. Any other clocked block may hold an
  else-less constant reset conditional that no later statement of the block
  overrides (the Migen/LiteX `...; if (sys_rst) begin q <= 0; ... end`): last
  write wins, so its registers get the same attributes, again with the body kept
  as written. The guard must be a reset-named 1-bit signal the block does not
  write, the arm nonblocking constant stores only, and a disagreeing declaration
  initializer declines the attributes rather than raising `reset-init-mismatch`.
  The attribute is what gives the reset its control role in synthesis and
  placement (the reset pass builds and pipelines its tree). A constant scalar declaration
  initializer or simple `initial q = CONST` on a register without such a reset
  is its power-on value only (`initial=` with `reset_pin=false`). The constant
  contents of an ARRAY, from its declaration (`mem [0:3] = '{1, 2, 3, 4}`), from
  `initial mem = '{…}` or from entry writes, are power-on contents only
  (`initial=<packed contents>` next to `= nil`, docs 08-memories; one per field
  for struct elements), so no reset is bound. An `initial` block overrides the
  declaration. Entry 0 is the element at the array's lower bound (`mem [1:4]`
  packs `mem[1]` lowest, dimensions linearize row-major), and each value keeps
  its element width and sign. A packed array that stays a flat register, and a
  registered array port, take them as one flat power-on value; an array nothing
  drives is a constant table. Next to an asynchronous reset the contents must
  equal the reset contents (`reset-init-mismatch` refuses others); so do those of
  a flat packed array or a registered array port next to a synchronous reset. An
  x or z bit of a memory's contents stays unknown (`?` in `initial=`), an entry
  the source never specifies reads 0 once another entry is specified. Not
  carried, with a `var-init-ignored` or `initial-ignored` warning: the x and z
  bits of a constant table (they read 0), a flat register with only some entries
  specified, contents of more than 2^20 bits (one literal holds less than 2^21),
  and the initializer of a constant table of more than 2^16 entries. A write
  dropped from an `initial` block leaves the power-on contents of its array
  unknown, except that a hierarchical one (`initial u.s[1] = …`) is dropped with
  the child unchanged. A `for` loop of an `initial` block is walked past
  `unroll_limit`, up to 2^20 iterations in the block, as it only gives values. A
  plain variable that nothing outside the `initial` blocks names can carry a
  constant from one statement to the next (`p = 4*k + 1; mem[k] = p[5:0];`),
  with blocking writes only;
- a variable can have several kinds of driver, each for its own bits: a delay
  line whose first entry is the input (`assign s[0] = d;` next to `always_ff
  @(posedge clk) s[i] <= s[i-1];`), two clocks, a clock and a latch, one latch
  per entry. One register would delay the combinational bits by a cycle, so
  `split_mixed_state` gives the variable one register per event list (clock and
  asynchronous resets) and one latch per latch process, named `<name>___q`
  (one per group of bits when the paths of the process write different bits:
  `if (we[i]) s[i] = d;` in a loop, or an arm that writes one field);
  `<name>` is the combinational value that every read sees. An unpacked array
  of this kind, or one that a latch writes, is one flat value in Verilog order
  and not a memory. Processes that write part of a variable and read a part that
  another one writes see its settled value, in any source order. Kept as a
  memory: an array that clocked processes write with `<=` and nothing else
  does, with one clock for each write port (also a packed one, when two clocks
  write the same entries at a runtime position), and one whose
  only other driver is a constant entry (`assign s[0] = '0;`, the zero register
  of a register file) unless it has power-on contents, an asynchronous reset or
  blocking writes. That entry is a write port too: it is unknown until the
  first clock edge, and a clocked write at a runtime position can replace it.
  Which bits a write at a runtime position reaches comes from its index
  expression and from constant conditions, not from a guard such as
  `if (a != 0)`. Refused by name: more than 2^20 bits (`mixed-drivers`),
  `$readmem` contents (`readmem-mixed-drivers`), an asynchronous reset that
  leaves out bits its process writes (`unsupported-partial-async-reset`), the
  same bits on two clocks (`multiple-clock-drivers`), a latch that loads what
  it holds (`always_latch if (en) s[0] = s[0] + d;`, `latch-contract`), a latch
  that is read and written in parts with `<=` on paths that are not known
  (`latch-partial-write`), an asynchronous reset that waits for another one
  which leaves the register alone (`async-reset-priority`), and a loop whose
  body writes its counter under a runtime condition (`loop-counter-write`). A
  latch written at a runtime position (`always_latch if (en) s[i] = d;`) is one
  latch for each group of bits. Not checked: a bit with both a combinational and a clocked
  driver, which is illegal, takes the combinational one;
- the parts of a concatenated target are written from the left, as Yosys and
  Verilator do: in `{i, w[i]} = x;` the second part selects with the new `i`;
- an interface variable that a child instance drives through a modport and the
  parent drives too, each its own bits, is one combinational value. It is
  refused (`unsupported-shared-net`) when the parent's part is a register;
- unpacked arrays lower to the `comp_type_array` declare + `store(mem,idx,v)`
  / `tuple_get(d,mem,idx)` memory vocabulary with `fwd=0` (Verilog
  nonblocking reads see old contents). An index whose type can leave the
  declared range (`reg [7:0] mem [2:9]` at a 4-bit address, a depth that is not
  a power of two, a wider address) spells the Verilog out-of-range rule out in
  the LNAST (`build_unpacked_address`): a write sits under the range check (an
  out-of-range write does nothing, never aliasing an entry), and the index is
  the offset's low clog2(depth) bits, so an out-of-range read returns the entry
  those bits select (what yosys' memory_map returns; any value refines X) and
  0 past a depth that is not a power of two. A whole read of a packed 2-D reg
  kept as a memory is its whole bit view (`q#[0..=N*W-1]`). The Pyrope writer
  re-emits both as ordinary code, so regenerated Pyrope needs no Verilog
  relaxation;
- a runtime-position packed write (`w[b] = x`, `w[b -: 4] = v`, an element of
  a combinational array kept as one packed bus, `arr[j][c +: 4] = v`) is a
  range `set_mask` (`w#[lo..=hi] = v`), blocking or nonblocking. A select
  chain flattens onto the root bus, so `resolve_packed_lvalue` records what
  each select leaves: a dynamic element index that can leave its array guards
  the write (Verilog writes nothing), and a part select that can leave its
  container (a member, an element) is clipped to it (`clip_window`: only the
  in-range bits are written, never the neighboring element's). A select of
  the root itself needs neither unless its position can be negative: the
  write already stops at the root's declared width. Whether a select can
  leave is judged by its VALUE (`selector_bounds`: `k*8` of a 2-bit `k` is
  0..24), not by its 32-bit type, so the byte-lane idiom stays one plain
  window. Every emitted position is non-negative by construction;
- a partial write into a variable stored as per-field leaves (a packed-struct
  local or function local, a bundle port) splices a copy of the fields the
  write can reach and stores those fields back (`emit_leaf_split_rmw`); the
  whole name is a phantom nothing reads;
- a runtime-indexed packed 2-D reg becomes a memory only when its range is
  DESCENDING: an ascending `[0:N-1]` array packs element 0 in its most
  significant bits, which a memory's packed view (entry 0 at bit 0) would
  mirror, so it stays a flat register.

Constant packed bit-selected clocks become named one-bit clock wires. Packed
vectors written by these processes lower to scalar register bits, each with
its own clock edge and reset attributes; a packed view preserves whole reads
and output ports. Their writes currently require constant nonblocking
destinations. Dynamic clock selectors, blocking writes to the split vectors,
and overlapping writes from different clocks are diagnosed.

Concurrent constant packed-bit/slice assignments and instance outputs lower to
one single-assignment wire per bit. Constant reads use those wires directly;
whole-vector and runtime-indexed reads use one assembled vector wire. This
preserves generated ready chains regardless of source order, including ascending
ranges and mixed slice/instance drivers. Overlapping static drivers warn and keep
the legacy source-ordered lowering (an arrayed instantiation broadcasting one
output onto one net bit is that shape); procedural, state, and dynamic
destinations retain their existing lowering too.

Counted `while` scans support runtime early exit when an adjacent constant
initializer, a conjunctive `counter < constant` bound, and a unique unconditional
unit increment prove termination without overflow. They lower to guarded
iterations within the normal unroll budget; arbitrary runtime loops still
diagnose. The counter's terminal value and all body side effects are preserved.

Constant unpacked parameter arrays can be passed to runtime functions. Partial
multidimensional array selects can supply subarray ports: remaining elements
are packed in declaration order, independently of native memory index order.

## Fixture discovery

A new ordinary regression is a `.v` or `.sv` file in `tests/sv/`; Bazel creates
`slang_<stem>` automatically. Name the top module after the file, or select it with `// :top: entity`. The shared
`tests/slang_compile.sh auto FILE` runner compiles it through native Slang and
compares the emitted Verilog with the source using default `lhd lec`.

Optional leading comments select additional expectations:

- `// :test: roundtrip` also emits Pyrope, recompiles it, and compares that result.
- `// :test: lec_no_x` also rejects introduced X/Z literals.
- `// :test: error` requires a clean compiler error with a structured diagnostic;
  optional `// :error: REGEX` matches the diagnostic message.
- `// :test: roundtrip_sim` value-checks the Pyrope round trip instead of
  running LEC (see below).
- `// :lec_timeout: N` raises the per-fixture LEC budget (watchdog 2N).
- `// :lec_solver: NAME` runs `lhd lec --set formal.solver=NAME`. With
  `lgyosys`, the native proof is cross-checked by lgcheck under
  `LGCHECK_EQUIV_TIMEOUT=<lec_timeout>`, and the fixture requires lgcheck's
  unbounded proof (crosscheck `exit_code` 0), not a bounded-clean window. Add
  the fixture to `_SV_LGYOSYS` in `BUILD` so it stages `//inou/yosys:scripts`.

These tests share the five-second internal LEC budget and ten-second watchdog
below. Dedicated tests remain for warning details, generated storage complexity,
file lists, determinism, and other behavior a value comparison cannot check.

## The coverage ladder

Paired behavior fixtures live in `../prp/tests/equiv`, beside their handwritten
Pyrope models. The legacy `slang_compile-*` names listed in that directory's
`fixtures.bzl` resolve to the shared reader matrix, so they do not create a
second compilation/test action. The ladder below covers backend-only cases.

`slang_ladder.bzl` pins each listed `inou/slang/tests/reader/*.v` source (those not
subsumed by a larger sibling fixture) to its strongest passing tier;
`tests/slang_compile.sh <tier> <file>...` enforces it
both ways (a regression fails, and an outgrown `error` entry fails until the
ladder is promoted). Tiers:

- `lec` — slang→LNAST→tolg→cgen Verilog, LEC-checked (`lhd lec`, default solver) against
  the source. The strongest tier. Slang tests leave the solver at its default;
  `lgyosys` is reserved for explicit cross-checks of the native LEC engine.
  The ladder uses `formal.work_budget=5` with a ten-second outer watchdog. An explicit internal
  timeout reports `LEC check: inconclusive`; equivalence remains unproven.
  Refutations, unsupported encodings, setup errors and watchdog overruns fail.
- `verilog` — compiles to Verilog; a known LEC gap is tracked in the ladder
  comment next to the entry.
- `lnast` — LNAST + `ln:` save/reload round-trip only.
- `error` — must fail cleanly with a structured diagnostic (used for the
  non-LRM sources slang correctly rejects, e.g. procedural writes to nets).

Run one: `bazel test --config=frontend //inou/slang:slang_compile-<name>`; all:
`bazel test --config=frontend //inou/slang:all`.

The ladder currently contains 91 sources: 77 LEC, 6 Verilog,
2 LNAST, and 6 expected-error cases. The exact expectations live
in `slang_ladder.bzl`. General Yosys round trips share the paired corpus in
`../prp/tests/equiv`; the old `yosys_compile.sh` sweep is removed. Dedicated
Yosys importer regressions reuse `../prp/tests/yvr_test.py` and these reader
fixtures, while solver soundness tests remain in `../yosys`.

Correct mixed signed/unsigned arithmetic and narrow (1- and 2-bit) signed
port/temp ranges (`add1`, `issue_047`, …) are now LEC-verified — a signed
operand in an unsigned expression zero-extends, and `materialize_conversion`
plus `int_min_str`/`int_max_str` carry the 1800 §11.8.2 sign rules.

The unknown-module (liberty cell instance) policy is pinned by the
`slang_blackbox` target; `tests/verilog/sky130_test.lib` is kept as the sky130
liberty sample.

## Which Verilog constructs to support (triage rule)

When a SystemVerilog construct fails to lower, decide whether it is a bug to fix
or a test to drop using three reference points — the standalone slang frontend,
the integrated Yosys Slang frontend, and our native reader:

1. **slang native frontend rejects it → out of scope, for sure.** slang v12.2 is
   the strictest valid-SV gate; if its frontend cannot elaborate the construct it
   is either illegal SV or non-elaboratable, so `--reader slang` has nothing
   well-formed to lower. Drop it (or keep it as an `error`-tier test when slang
   rejects it *cleanly*).
2. **`read_slang` handles it → we must support it too.** A construct yosys's
   built-in `read_slang` lowers is a real, synthesizable RTL idiom; both
   `--reader slang` and `--reader yosys` should match it. A failure here is
   a genuine bug to fix.
3. **`read_slang` fails but slang native succeeds → it depends.** The construct is
   valid SV (the frontend accepts it) but the integrated Yosys Slang frontend's RTLIL
   conversion cannot handle it. Try to support it in our native lowering —
   unless it is a non-synthesizable construct (`$foo` system tasks,
   simulation-only strangeness), in which case dropping the test is fine.

### Running the three checks

```
# 1. standalone slang frontend  (valid-SV gate; NOT always installed locally)
slang foo.sv

# 2. bundled Yosys with integrated Slang, no separately loaded plugin
./bazel-bin/inou/yosys/yosys2 -p "read_slang foo.sv"

# 3a. LiveHD native reader (slang-library based)
lhd compile --reader slang       foo.v --emit-dir pyrope:out/
# 3b. LiveHD Yosys reader
lhd compile --reader yosys foo.v --emit-dir verilog:out/
```

**When standalone `slang` is not installed**, use `--reader slang` as a proxy for
check 1: the native reader embeds the same slang v12.2 frontend, so a clean
elaboration that merely hits a lowering gap surfaces as an `unsupported-*`
diagnostic (`"pass":"inou.slang","category":"unsupported"`), whereas a frontend
rejection surfaces with slang's own diagnostic code (e.g.
`AssignmentPatternNoContext`). So an `unsupported-*` from `--reader slang` ≡
"slang native succeeds" (case 2/3); a slang frontend code ≡ "slang native
rejects" (case 1).

Worked examples (`inou/prp/tests/equiv/`), both now supported by `--reader slang`:

| test | standalone slang | yosys-slang | `--reader slang` | equiv test |
|---|---|---|---|---|
| `hier_value.v` (`HierarchicalValue`) | ✅ | ✅ | ✅ (read as a `ValueExpressionBase`, `slang_expr.cpp`) | `:type: equiv` (prp-equiv + prp-v2prp2v round-trip) |
| `assign_pattern.v` (`SimpleAssignmentPattern` lvalue) | ✅ | ❌ | ✅ (`assign_to_pattern`, `slang_lvalue.cpp`) | `:type: equiv_slang` (yosys can't read the `'{...}` lvalue) |

### equiv testing: `:type: equiv` vs `:type: equiv_slang`

`inou/prp/tests/equiv/<name>.{prp,v}` golden pairs are LEC'd top-only. The `.prp`
header's `:type:` selects how the readers are exercised:

- **`:type: equiv`** (default, `prplib.run_equiv`): the `.prp` lowers to Verilog
  and lgchecks against the golden `.v` (yosys `read_verilog`). The matching
  `prp-v2prp2v-<name>` target additionally round-trips the `.v` through
  `--reader slang` → Pyrope → Verilog, checking the emitted Pyrope against the
  hand-written twin and the generated Verilog against the original. Use when
  yosys can read the `.v` (e.g. `hier_value.v`, plain module name).
- **`:type: equiv_slang`** (`prplib.run_equiv_slang`): for a `.v` that yosys's
  `read_slang`/`read_verilog` cannot ingest (e.g. `'{...}` assignment-pattern
  lvalues in `assign_pattern.v`). The `.v` is read by the NATIVE `--reader slang`
  into clean cgen Verilog (implementation) and lgcheck'd against the
  `.prp`-generated Verilog (reference) — so only `--reader slang` is on the hook,
  and no yosys read of the original `.v` is needed.

The `:pyrope_top:`/`:verilog_top:` header tags pin the (differently-named) top on
each side. Pick `equiv` when both readers can read the `.v`; `equiv_slang` when
only the native slang reader can.

Run the automatically discovered SV corpus with
`bazel test -c opt //inou/slang:integration`. Each fixture remains an individual
Bazel test, so failures identify the source and runtimes stay bounded, except the
sets that run as one target apiece through `slang_compile.sh auto FILE...`: the
`// :test: error` clean-rejection sets (`slang_derived_clock_rejects`,
`slang_reader_rejects`) and the `// :test: warning` constant-clock set
(`slang_const_clock_warns`: a clean compile, a `// :warning:` regex, and
`// :verilog_re:` checks that the register was simplified away). Each failure
still prints `FAIL(<top>)` naming the fixture. A new fixture is grouped by adding
it to the matching `_SV_*` list in `BUILD`.

`// :test: roundtrip_sim` emits and recompiles Pyrope, then checks the
re-emitted Verilog without LEC. This profile covers behavior the formal encoder
cannot represent, such as flop-driven clocks; it does not claim a proof or
accept an unsupported LEC verdict. Ordinary roundtrips still use LEC.

1. Every `// :verilog_re: ERE` header must match the re-emitted Verilog and no
   `// :verilog_not_re: ERE` may (for example, an asynchronous reset must keep
   its sensitivity list in every block).
2. The sibling `<stem>_tb.prp` Pyrope testbench (`import("lg:<top>")`, `tick`
   directed vectors, `assert`) runs under `lhd sim lg:` with
   `sim.unknown_zero=true`. Native simulation is cycle-based: each `step` is
   one reference-clock cycle, so edge polarity, a reset asserted between edges,
   and sub-cycle toggles are not observable there. Pin those with step 1.
3. An optional `<stem>_tb.v` event-level bench (it must `$fatal` on mismatch)
   runs under Icarus only with `LHD_EXTERNAL_SIM=1`, for example
   `bazel test --test_env=LHD_EXTERNAL_SIM=1 //inou/slang:slang_writer_divclk`
   with iverilog/vvp on `PATH`. The default suite needs no external simulator.

The discovered integration cases reserve four Bazel CPUs each so concurrent
frontend/solver jobs do not exhaust the fixed LEC watchdog through resource
contention. Synthesis integration cases in `//inou/prp:integration` run exclusively.

With a top (`--top`), modules outside its hierarchy are not elaborated by default
(Slang's `IgnoreUninstantiatedModules` policy), so unfinished or simulation-only modules in a
source bundle cannot fail the read; syntax errors everywhere and semantic errors within the
selected hierarchy remain errors. `--set compile.slang.ignore_uninstantiated_modules=false`
elaborates every module. Vendor RTL that hides simulation-only code between
`// synopsys translate_off` and `// synopsys translate_on` (the `synthesis` and `pragma` spellings too,
with or without a space after `//`) is excluded by default, matching synthesis semantics.
`--set compile.slang.translate_off=false` keeps that text for parsing and lowering instead.
The default enables slang's `--translate-off-format` for all three spellings; an unclosed
region is still an error. Explicit raw `--translate-off-format` arguments replace this list. Both are covered by `//inou/slang:slang_vendor_bundle_options`. The separate upstream argument
`--allow-use-before-declare` supports legacy declaration ordering, and remains opt-in.
Unfinished reference RTL that must not even be parsed belongs inside a Verilog
`` `ifndef SYNTHESIS `` guard. Define it explicitly with `-- -DSYNTHESIS=1`.
The HighTide run uses that define.

`--set compile.specialize_modules=true` opts into the existing cross-instance
specializer before legalization. It folds constants per instance binding (up to 64 contexts per definition,
including a stateful definition), retains the original design roots,
and drops unused generic definitions. Loop legalization independently inlines
affected instances and defers their loop verdict until the existing cprop/bitwidth
cleanup, so a constant-configured router
does not require this optimization flag. Dynamic feedback still fails cycle
checking. The default remains false.

A `synth.liberty` RAM cell is bound as an opaque macro when the instance resolves
to the injected Liberty declaration. By default a module of the same name in the
design sources (a behavioral SRAM model shipped next to the `.lib`, a fakeram stub)
is shadowed by the macro, like Yosys `read_liberty -overwrite`, and a
`liberty-macro-shadows-module` note names it. With
`--set compile.slang.liberty_macro_precedence=false` the collision fails the read
instead: slang reports `DuplicateDefinition`, and with that diagnostic silenced the
reader still refuses it as `liberty-memory-name-collision`.

### Hard macros, vendor stubs and Yosys-style netlists

These serve flows whose reference is Yosys/ORFS, where the Liberty/LEF view of a macro
replaces whatever the sources say about it. `liberty_macro_precedence` and `liberty_cells`
are on by default (`--set compile.slang.<flag>=false` turns them off); the others are
opt-ins (`--set compile.slang.<flag>=true` or the value shown).

| flag | effect |
| --- | --- |
| `liberty_macro_precedence` (default true) | a `synth.liberty` RAM macro WINS over a same-named design module, like `read_liberty -overwrite`: the declarations go into a slang library of the highest priority, every instantiation of that name binds to the macro pins, and the shadowed source module (a vendor behavioral model, a wrapper that re-instantiates the macro under its own name) is never elaborated |
| `liberty_allow_truncation` | a wider actual on a narrower macro input keeps the low bits, as Verilog does, and `liberty-memory-port-truncation` becomes a warning instead of an error. The upper address/data bits are really discarded: use it only when the reference design does the same |
| `liberty_cells` (default true) | a module that no source defines but the selected Liberty does (a standard cell such as `BUFx2_ASAP7_75t_R` instantiated by a vendor-primitive stub) is bound as a typed, opaque cell instance with the Liberty's pins and directions, like a RAM macro (a `bundle` is one scalar port per member, e.g. `D0, D1, QN0, QN1` of the two-bit `DFFHQNV2Xx1_ASAP7_75t_R`; see `pass/liberty/README.md`). A source definition of the name always wins |
| `blackbox_attribute` | a module marked `(* blackbox *)` is its interface only: ports are declared, no body is built, and every instance stays an opaque `Sub` (the LEF/Liberty macro) instead of an empty module whose outputs read as unknown |
| `unconnected_input=zero\|one` | an instance input left open reads that constant instead of `x`. Yosys folds a vendor primitive whose controls are open (BUFG_GT's CE/CLR) into its enabled state; an unknown select keeps the whole enable cone as logic on a clock net |
| `flatten_state_arrays` | a one-dimensional unpacked state array without power-on contents is one packed register vector (constant selectors are element offsets, a runtime selector a shift/mask) instead of a Memory with one port per access site. NyuziProcessor's `pending_stores` has 375 read and 360 write ports, which otherwise take hours to bit-blast |

A port listed twice in a module header (`input a, input a`) is accepted by `--compat=vcs`
(`Redefinition` becomes a warning); the first declaration is the port, the later ones add
neither an IO nor an instance connection.

### Passive SystemVerilog interfaces

The direct reader lowers passive interface connections through the existing
LNAST tuple and module-call machinery. Named `input` and `output` modport members
become separate `<port>__in` and `<port>__out` bundles; no new graph node type is
needed. Supported members are uninitialized integral signals, including packed
arrays and packed structs, with value/type parameters. Interface instance arrays,
generated instances, forwarding through module ports, and registered writes to
output members are supported. Connected interface types participate in module
specialization; interface-bearing instances retain their own elaborated bodies.

Procedural or continuous logic inside an interface, unpacked signal arrays,
undirected interface ports, and modport `inout`, `ref`, expressions or methods
are rejected explicitly. This does not provide DPI or simulation file-operation
support. Combinational-loop checking remains enabled.

`//inou/slang:slang_passive_interfaces` compares emitted hardware against Yosys
`read_slang` for payload types, forwarding, array ordering, different connected
shapes and registered outputs, and checks unsupported-interface diagnostics.
