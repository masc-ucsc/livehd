# pass/liberty — Liberty cell behavioral models

`//pass/liberty:timing_model` also supplies an independent native NLDM reader for
the timing-closure proxy. It preserves per-library units and slew thresholds,
supports scalar/one-/two-dimensional delay, transition and setup tables with
template/local axes, and retains conditional/unateness/clock metadata. Bus members
inherit bus attributes and can override their own capacitance, function or timing
groups; explicitly listed members do not manufacture unused bits from a wider
shared bus type. A member is one bit or a range (`pin (Q[7:4])`), and `pin (A, B)` is one pin per name.
A `bundle` is one scalar pin per `members` name, in that order (the bundle name is no pin); a member
inherits the bundle's attributes and timing groups the same way a bus bit does. A bus or bundle named in a
`function`, `when` or `related_pin` stands for its member at the same position as the pin that states it
(OpenSTA's `bitSubExpr` rule: `bundle (QN) { function : "IQN"; timing () { related_pin : "D"; } }` pairs
QN0 with D0) when the widths agree; from a scalar pin or another width, and always for `related_bus_pins`,
the arc comes from every member. Tables interpolate/extrapolate in ps/fF without a timer or
external process. Invalid syntax/data throws; unsupported table models remain
explicitly unavailable on the affected arc. Duplicate cell names across corners
are rejected. Behavioral model generation and its defaults remain unchanged.

`//pass/liberty:liberty_merge` turns a `synth.liberty` list (`a.lib,b.lib,...`, read in order like repeated
OpenROAD `read_liberty` calls) into ONE library group per inferred corner, so every reader keeps taking a single
file. Libraries at one operating condition (`nom_process`/`nom_voltage`/`nom_temperature`) merge and keep the first
model read of each cell (a later different one is a warning); a cell modelled differently at another condition makes
both libraries corner-specific, and a library that conflicts with none joins every corner. A table template
redefined under the same name with other axes is renamed for its library. A library of other units is not merged:
the kernel hands it to the timers like a `synth.macro_liberty` file. The kernel (`resolve_liberty` in
`lhd/lhd_kernel_common.cpp`) writes the merged files under `<workdir>/liberty/`, ranks the corners by the FO4 delay
of their smallest inverter (slowest: mapping, sizing, setup; fastest: hold) and reports them under
`-d synth.liberty`.

Numeric simple attributes read by LiveHD accept decimal and scientific literals, variables, parentheses,
unary signs, and binary `+`, `-`, `*`, and `/`. A declaration takes effect at its statement and is visible
in its group and nested groups. For example, `VDD = 0.07; nom_voltage : 0.63 + VDD;` gives a nominal
voltage of 0.70. Numeric custom attributes declared with `define(name, group, float|integer)` use the same
arithmetic. Undefined variables, division by zero, trailing tokens and non-finite results are errors.
The readers resolve each library before comparing corners or passing it to an external mapper or timer.
In the eight level attributes of `input_voltage` and `output_voltage`, undeclared `VDD`, `VSS`, and
`VCC` retain their Liberty operating-condition semantics. A `voltage_map` associates a rail with a power
pin. Arithmetic in `nom_voltage` uses the explicit variable declaration above.

`lhd pass liberty gensim <file.lib> --emit-dir lg:models` uses LiveHD's Liberty reader
to emit LGraph behavioral models for LEC and simulation. Each model preserves
the Liberty cell name and pin names. For a combinational cell, each output
implements its own `function`. Models use a sum of products for up to 16
inputs and the parsed expression for wider cells. Tie cells expose their
constant outputs. These models resolve cell instances emitted by both the ABC
and native technology mappers.

```
lhd pass liberty gensim file.lib --emit-dir lg:models
# then: cgen(lg:abc_netlist) + cgen(lg:models) is a complete Verilog design
```

ABC's `read_lib` drops sequential cells, so the ones `pass abc` can map onto
are read from the Liberty text by `liberty_dff.cpp` (`resolve_dff_cells`) and
modeled from their `ff` / `latch` / clock-gate groups: the plain DFF pick and
its drive ladder (`Flop`, `Flop(Not(D))` for a QN cell), the asynchronous
clear/preset flops (`Flop` with an async `reset_pin`), the integrated
clock-gate cells (`CLK & Latch(!CLK, EN|SE)`), and the transparent data-latch
cells (`Latch(din=D, enable=CLK)`, through `Not` for an active-low enable or a
QN output, with the Latch's own `reset_pin` for a clear/preset latch). Every
other sequential cell is skipped.

Both synthesis mappers use the same integrated clock gate (ICG) drive ladder.
For each rung, the smallest eligible gate sets the minimum drive strength,
output capacitance limit and fanout limit where Liberty states them. A gate
from the same library that meets these limits can win on lower clock energy.
The estimate sums the center entries of the `internal_power` tables for the
clock input and the clock-to-output transitions modeled by the initial gate.
Each transition uses the worst condition because enable activity is unknown.
Lower `cell_leakage_power` (or the largest `leakage_power` state value when
the scalar is absent) breaks ties and decides when only leakage is available.
Missing data never counts as zero. Without comparable power data the order
is smaller area, no test pin, then cell name. The remaining rungs keep the
first gate's pin names.

No scan of `liberty_dff.cpp` holds a library in memory. `liberty_stream.hpp` reads a Liberty file (a `.gz` one
decompressed) a block at a time, drops the comments on the way, and hands a visitor one `cell (name) { body }` at a
time plus the library text that is not a cell (units, table templates, bus types, wire loads); a library with CCS
tables is gigabytes and the largest thing in memory is one cell body. A visitor that names the cells it wants
(`scan_logic_cells`) never stores the others, and one that needs no cell (`default_wire_load`) stops at the end of
the first library. Every inventory a caller needs together is filled by ONE pass (`tech_proxy`, `Cell_library`). A
library that states an attribute, a template or a bus type after one of its cells is read a second time with its
whole header known, and an input that fails part way (a truncated `.gz`) contributes nothing, like an unreadable
file. `Cell_library` is the one reader that still owns the text (`contents`: the placer's timers parse that
snapshot), read with one allocation.

`liberty_abc_view.hpp` writes, from the same stream, the part of a library ABC's Liberty reader looks at: every
statement and group whose key that reader has a lookup for (the header's units, templates and wire loads; per cell
the attributes, pins, functions, NLDM timing and power tables), cut the way ABC's tokenizer cuts them and copied as
written. CCS, LVF and noise tables, power pins, constraint arcs and user attributes are dropped, which is nearly
all of a multi-gigabyte library. `pass.abc` hands ABC this view instead of the file (`pass/abc/abc_scl.hpp`), so
the mapper's library costs one cell body of memory to prepare; `//pass/abc:abc_scl_test` holds ABC reading the view
equal to ABC reading the file. A new key in ABC's reader (an ABC repin) needs the key added to `kKept` and
`kAbcViewVersion` bumped; that test fails on a library that uses it until then.

`liberty_slim.hpp` is the same library without the tables of the signoff models: CCS timing, noise and power
(`output_current_*`, `receiver_capacitance*`, `ccsn_*`, `dynamic_current`, `leakage_current`, ...), LVF
(`ocv_sigma_*`, `ocv_mean_shift_*`, `ocv_std_dev_*`, `ocv_skewness_*`), ECSM and the noise immunity curves
(`kDropped` is the whole list). No reader here takes anything from them -- mapping, sizing and timing use the NLDM
tables -- yet they are nearly all of a library characterized for signoff, and every reader walked past them on each
of its passes: a run made eight passes over the file and hashed it twice. `write_slim` cuts those groups out, and
drops the comments, in ONE pass that holds one statement at a time (a 3 GB CCS library: 0.8 s, 6 MB of memory, a
104 MB copy). Everything else is copied as written, so a group this list does not name stays.

The kernel (`slim_liberty` in `lhd/lhd_kernel_common.cpp`, behind `resolve_liberty`) tries the pass on any
`synth.liberty` file over 16 MB, keeps the copy under `<workdir>/liberty/` when it is under half the library, and
hands that copy to every reader: the scans above, the mapper's library, the timers. The copy is named by the
library's path, size and time of last write, so the next run finds it without opening the library; a library with
nothing to leave out is remembered (`<id>.whole`) and read as it is. `lhd synth` on that 3 GB library with a
one-flop design: 54 s before, 2.9 s the first time and 1.4 s after (0.5 s of it the run fingerprint hashing the
file), with the timers on in 0.6 s more and 760 MB. `-d synth.liberty` says which file is read.

`liberty_slim_test` holds every scan of `liberty_dff.hpp` and the NLDM reader (`timing::parse`) to the same
answer from the copy as from the file, `//pass/abc:abc_scl_test` holds ABC to the same library, and
`//lhd/tests:lhd_synth_liberty_slim_test` the flow to the same QoR, diagnostics and timing report. To hold a PDK
library to it (checked this way: ASAP7 NLDM, CCS and CCSN, sky130 hd/hs, gf180, NanGate 15 nm NLDM and CCS):

```
bazel test --config=all //pass/liberty:liberty_slim_test --test_env=LHD_SLIM_LIBS=/abs/a.lib:/abs/b.lib.gz
```

A reader that starts to use one of the dropped models takes its group out of `kDropped` and bumps `kSlimVersion`.

Every Liberty scan, and the quoted-string and brace matching under the cell readers, finds its next character
eight bytes at a time (`text_scan.hpp`): a library is mostly quoted tables of numbers, and each byte of it used to
go through a per-character compare. `lhd --bench` counts the passes a run makes as the `liberty.scan` region.

### Ports: `pin`, `bus`, `bundle`

Every scan of `liberty_dff.cpp` (the instance interfaces of `scan_memory_cells` / `scan_logic_cells`, the output
drives, the combinational and constant inventories, the flop / latch / clock-gate picks) reads a cell's ports through
one enumerator, `cell_ports`:

- Only the groups the cell states ITSELF are ports. A `pin` nested in a `test_cell` (the scan view of a flop), in a
  `bus` (a per-bit override) or in a `bundle` is not another port of the cell.
- `pin (A, B) { ... }` is one port per name. A `bus` is one port; its range is its `bus_type` (cell scope first,
  then the library's).
- `bundle (N) { members (A, B); ... }` is one SCALAR port per member, in `members` order, as OpenSTA and a Verilog
  view of the cell have it (ASAP7 `DFFHQNV2Xx1`: `CLK, D0, D1, QN0, QN1`). The bundle name is not a port. A member
  takes the bundle's attributes and groups (`direction`, `function`, capacitance, limits, `timing`,
  `memory_read`) unless its own `pin` group inside the bundle states them, and a bundle named in a `function` is
  the member at the same position. A bundle with no `members` leaves its cell out (skipped, with the reason).

A multi-bit state cell (`ff_bank` / `latch_bank`) is therefore an ordinary opaque instance: typed ports,
clock-edge outputs marked as registered boundaries, output drives, and NLDM arcs per member. It is a state cell
(`sequential_cell_names`) but never the register pick -- the mapper banks no multi-bit flops -- and
`gensim` emits no behavioral model for it, as for every sequential cell outside the picks.

Not read, where OpenSTA reads them: `bus_naming_style` other than `name[bit]`, `include_file`, `scaled_cell`,
timing `mode`, `statetable` semantics (the cell is only known to hold state) and `related_bus_equivalent`.
A bus type must state `bit_from`, `bit_to` and `bit_width` for an instance interface (the order of a Verilog
range is not guessed).

The shared text scanner skips quoted timing-table payloads and complete nested
groups when extracting top-level scalar attributes. It retains the existing quote
delimiters and malformed-input behavior; braces inside quoted strings do not
change group depth. This reduces scanning work without changing library contents
or cell selection.

`lhd synth` and `lhd compile` also use explicitly selected `synth.liberty`
RAM cells as typed, opaque module interfaces. Scalar, bus and bundle-member pin directions,
widths and declaration order come from that library. The direct Slang reader
resolves named SRAM instances without `--ignore-unknown-modules`; unrelated
unknown modules remain errors. Mapping keeps those instances, with no generated
memory RTL, flop array, or fabricated functional model. Implicit truncation of
an SRAM input is refused rather than silently discarding address or data bits.
Two opt-ins (`--set compile.slang.<flag>=true`, default off) match a Yosys/ORFS reference:
`liberty_macro_precedence` lets the macro win over a same-named source module, and
`liberty_allow_truncation` keeps the low bits (with a warning) as Verilog does. See
`inou/slang/README.md`.

This is binding of an explicitly instantiated macro, not automatic substitution
of an inferred array based on dimensions (`synth.memory=sram` generates its own macro views for
arrays that have no cell here: `pass/synth/README.md`). A Liberty `memory()` group and its
timing arcs do not establish read/write collision, forwarding, reset or
cross-port priority semantics. Such inference needs a compatible functional
contract and, where required, an external adapter. In particular, per-bank
LEF/Liberty cells require real bank decoding and read-bank selection; the macro
name alone does not establish its address width or capacity.

Clock-edge-only SRAM output timing arcs mark the corresponding opaque output as
a registered boundary in the graph declaration. Combinational or unspecified
outputs keep their dependency arcs; this does not create a functional RAM model.
The nested bit-range cycle check uses the same per-output boundary as port reach.

The memory inventory skips cells it cannot represent (a non-RAM `memory()`
type such as `rom`, an `inout` pin, an unresolved `bus_type`, a malformed
width) instead of failing every read of the library; instantiating such a cell
remains an unknown-module error. `internal` pins are not ports. A `bus_type`
resolves against cell-scope `type()` groups first, then the library's. A
reused `lg:` directory keeps a matching body-less RAM declaration and replaces
one left by an older `.lib`; a same-named module with a body is refused.
