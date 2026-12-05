# pass/tmap — the native technology mapper

`pass/tmap` covers a logic network with the combinational cells of a Liberty
library. It is LiveHD code and links no ABC. It is the first step of
[2t-tmap](../../todo/livehd/2t-tmap.html), with the gate sizing of step 6; the
later steps (choices, placement-aware mapping, the technology DB) build on it.

It is opt-in. The default mapper of USYN is still the ABC provider.

```
lhd synth design.v --top top --set synth.mapper=usyn --set pass.usyn.tmap=native \
    --set synth.liberty=cells.lib --workdir W
```

## Where it plugs in

| Interface (`pass/synth`) | Name | Used by |
|---|---|---|
| `Tmap_provider` (`tmap.hpp`) | `native` | `pass.usyn.tmap=native` |
| `Cone_provider` (`cone_map.hpp`) | `native`, `native.color`, `native.color.delay` | registered; placement still asks for the `abc` ones |

Both run the shared region pipeline (`synth::Region_driver`) over
`Tmap_backend`, a `synth::Region_backend`. Preparation, partition, memory
modules, registers, clock gates and read-back are the ones the ABC provider
uses. The backend keeps latches as they cross (`preserves_latches`).

The library `//pass/tmap:pass_tmap` is `alwayslink` and registers the providers
at load. `//lhd` links it in every build. With `--define=livehd_abc=false` the
whole path runs with no ABC in the binary: `pass.usyn.tmap=native`,
`lhd pass liberty gensim` for the cell models, and `lhd lec` on the mapped
netlist (see [the ABC-free build](../../lhd/README.md#abc-free-build)).

## Files

| File | Content |
|---|---|
| `truth.hpp` | 64-bit truth tables of up to 6 variables |
| `match_library.{hpp,cpp}` | Liberty cells indexed by the function they compute under every input permutation and input negation |
| `mapper.{hpp,cpp}` | the subject graph (`Subject`), `subject_from_lnet`, the mapper (`map`) and the netlist timer (`time_netlist`) |
| `sizer.{hpp,cpp}` | gate sizing and pin swap of a mapped netlist (`size_netlist`) |
| `tmap_backend.{hpp,cpp}` | the `Region_backend` |
| `tmap_provider.cpp` | the `Tmap_provider` and the cone providers |
| `test_library.hpp` | test support: small libraries and bit-parallel simulation |

## Method

1. **Match library.** Each single-output combinational cell of up to 6 inputs
   is a candidate. Cells of the same function are one class, and the class
   keeps its smallest cell: the cover does not choose a drive strength, the
   sizing after it does. Each class is entered under every input permutation and input negation. A lookup
   takes a truth table and a leaf count and returns the cells that compute it,
   with the pin of each leaf and the leaves that must be complemented. The
   parsed library is reused while its path, size and modification time match.
2. **Subject graph.** A structurally hashed AND/XOR graph with complemented
   edges, built from the region's LUT network. A LUT of more than two inputs is
   expanded on its inputs. XOR nodes are used only when the library has an XOR
   or XNOR cell; otherwise an XOR is three ANDs.
3. **Cuts.** Priority cuts of up to 6 leaves with their truth tables, 12 per
   node besides the node's fanin cut. Supports are reduced and dominated cuts
   dropped.
4. **Both phases.** Every node is mapped in both phases. A phase is a library
   cell over a cut, or an inverter on the node's other phase.
5. **Rounds.** One delay round picks the fastest cover. Two area-flow rounds
   rebuild the cuts ranked by area flow and choose, per phase, the cheapest
   cell that meets the phase's required time. Two exact-area rounds then choose
   by the area a cell really adds or frees in the cover. A target the delay
   round cannot meet is relaxed to what it reached. Every round is one forward
   pass: no trial networks, no backtracking.
6. **Fanout.** Past `pass.usyn.max_fanout` cell readers a net is driven
   through a balanced tree of the library buffer.
7. **Sizing.** With NLDM tables and a required time, the cells of the cover
   are sized (`sizer.hpp`). A full timing of the netlist precedes every sweep.
   One sweep moves the latest input of a cell with negative slack to another
   pin that reads the same way, when that helps. Up to three delay sweeps then
   move such a cell to the next larger cell of its function, and up to two
   area sweeps move cells back down. A move is judged on the cell's local
   region: its output, and the nets that drive it, which see other pins. An
   area move may not make a slack negative, nor a negative slack worse. The
   netlist keeps its structure.
8. **Timing.** With NLDM tables the rounds use each pin's delay at a reference
   slew and load. The mapped netlist is then timed with the load and slew every
   cell really sees, and that is the delay the region reports. A library
   without tables maps with unit delays, is not sized, and reports cell depth.

A library with no inverter, or with no cell of the 2-input AND class in either
phase, is refused with a `pass.tmap` diagnostic.

## Boundary and target

`synth.delay` (or the SDC-derived budget of fused synthesis) is the
required time of every region output. Without one a region is mapped for its
best delay and not sized. A cone provider call reads the arrival
and slew of every input and the required time and load of every output from its
`Cone_boundary`.

The ABC provider's physical tail is not read: `tmap_pre`, `area_relax`,
`boundary`, `boundary_buffer`, `boundary_drive`, `boundary_rounds` and
`io_load` have no effect with `tmap=native`.

## Cache

Regions are cached like the ABC provider's, under `usyn_cache/tmap/native`
(beside the ABC regions, so one workdir can alternate providers and keep both
warm). The key includes `//pass/tmap:tmap_salt`, a hash of the mapper sources
over `//pass/synth:synth_salt`: the first run after a change to this directory
is a full miss.

## Measured (2026-12-05)

asap7 RVT FF, `synth.mapper=usyn`, the lhdsuite SDC of each core, default
`tmap_trials=2`. Area is combinational cell area, delay the worst path of
`lhd` STA after mapping (no placement), time the mapping of all regions.

| Design | Provider | Cells | Area | Worst path (ps) | WNS (ps) | Map (ms) |
|---|---|---|---|---|---|---|
| picorv32 | native | 6,495 | 702.7 | 660 | +326 | 184 |
| picorv32 | native, not sized | 6,495 | 685.9 | 738 | +250 | 143 |
| picorv32 | abc | 4,939 | 534.8 | 801 | +190 | 1,008 |
| picorv32 | abc, `tmap_pre=` | 6,228 | 666.4 | 638 | +347 | 510 |
| ibex | native | 16,057 | 1,721.9 | 1,342 | −491 | 556 |
| ibex | native, not sized | 16,057 | 1,678.8 | 1,427 | −575 | 422 |
| ibex | abc | 12,564 | 1,290.1 | 1,521 | −721 | 3,602 |
| ibex | abc, `tmap_pre=` | 15,632 | 1,636.2 | 1,791 | −991 | 1,221 |
| dino | native | 17,100 | 1,711.0 | 1,703 | −717 | 492 |
| dino | native, not sized | 17,100 | 1,685.2 | 1,710 | −724 | 392 |
| dino | abc | 15,093 | 1,477.8 | 2,127 | −1,139 | 1,970 |
| dino | abc, `tmap_pre=` | 17,315 | 1,665.2 | 1,859 | −873 | 1,414 |
| minion | native | 237,490 | 24,893.1 | 2,004 | −1,156 | 8,565 |
| minion | native, not sized | 237,490 | 24,226.3 | 2,342 | −1,542 | 6,778 |
| minion | abc | 184,744 | 18,951.0 | 2,724 | −1,924 | 35,864 |

- Against the default ABC provider the native netlist is 12 to 26% faster and
  16 to 34% larger, and maps 4 to 6.5 times faster.
- Sizing buys 0.4 to 14% of the worst path for 1.5 to 2.8% of the area. On
  dino it buys 14% in the critical region's own timing (729 to 619 ps) but
  0.4% on the worst path of the design, which chains several regions.
- Against ABC without its `&dch` step (`tmap_pre=`) the unsized area is
  within 3%. Most of the area gap is therefore the structural choices the
  native mapper does not read yet (step 4 of the plan), not the cover.
- The area rounds matter: with delay-only mapping picorv32 is 1,130.2 in area
  at the same delay.
- `lhd lec` proves the mapped netlists of the 8-bit ALU of the smoke test and
  of the dino ALU and control at `formal.effort=proof`, the last two also
  sized under `synth.delay=100` (a quarter of the ALU cells are then x2 or
  larger). Whole dino ends in `timeout-budget` for both providers.
- Tried and not kept: a load term in the delay of the cover rounds, from the
  fanout of the subject graph (step 3 without calibrated weights). It made ibex
  and dino slower and 4 to 7% larger.
- Tried and not kept: timing the rise and the fall of every signal apart in
  the region timer and the sizing, instead of the worst table of an arc. It
  was under 1% better on picorv32, ibex and dino (654, 1,340 and 1,699 ps) and
  10% worse on minion (2,215 ps, TNS −7.67 against −6.04 µs). Against the
  design STA of the dino ALU (376 ps) it read 356 ps: as far off as the worst
  table, on the other side.

## Not yet

- The other moves of step 6: remapping a cut, absorbing or exposing an
  inverter, cloning an overloaded driver, and re-sizing against the exact
  boundary of the whole design (`refine`). Sizing is per region, against the
  region's budget.
- Sizing against the design. A region is sized alone: its inputs arrive at 0,
  its outputs are required at the budget, and a region input is charged for a
  larger pin as if an inverter drove it. A path that chains regions, and a
  register output read by many regions or instances, are not seen as they
  are. Pin swap gains in every region timer and on ibex, and loses on the
  worst path of dino (1,646 to 1,703 ps). The worst path of minion starts
  with 818 ps of clock-to-Q on one overloaded register output, of 2,004 ps.
- The load-slew delay model of the cover rounds (step 3).
- Structural choices and the direct `Xag` + `Xag_choice` handoff from USYN
  (step 4). The mapper sees the CMOS-expanded network USYN emits.
- Multi-output cells (step 2). Full and half adders are not matched.
- One pin assignment per function, input order and negation in the cover
  rounds. The pin swap of the sizing moves the latest input afterwards.
- The `native` `Io_mapper` and the placement callers (step 5); high-fanout
  nets handed to placement as virtual buffer trees (T25).
- The mapping report still prints the ABC-only physical knobs.

## Tests

```
bazel test -c opt --config=all //pass/tmap:all //lhd/tests:lhd_tmap_native_smoke
```

`mapper_test` checks every cover against bit-parallel simulation of its
subject graph, over random graphs and three option sets. `sizer_test` checks
each move on hand-built netlists over a small timed library.
`tmap_provider_test` links no ABC. The smoke test maps an ALU with
`sky130hd.lib` and proves it with `lhd lec`.

## References

The method follows emap (A. Tempia Calvino, G. De Micheli, *Technology Mapping
Using Multi-Output Library Cells*, ICCAD 2023, and mockturtle's `emap.hpp`)
and the area-flow and exact-area rounds of ABC's mappers. Neither code is
used. See `docs/acknowledgement.html`.
