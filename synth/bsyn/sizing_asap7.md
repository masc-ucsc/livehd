# Reducing repeated sizing in BSYN

Two kinds of reuse save different work. A multiplier comparison has
already sized its winner. Publication can take that exact graph, the
fanout and sizing reports and the color index. Keep this graph only
through the current mapper call, before the timing-only SRAM rewrite.

An incremental invocation starts with the ordinary independent mapped
colors. A [sizing plan](../../pass/tmap/size_plan.cpp) can then restore
the legal moves on matching definitions. Search the changed definitions
and their immediate boundary cells. All decisions still see the entire
timing graph, including wire loads, virtual buffers and constraints.

## Rocket shift edit

Run the RocketTile filelist at 800 ps with the nine-input ASAP7 Liberty
(SHA-256 prefix `044efdec00038447`), 7 nm, four jobs, SRAM above 257
bits, fanout audit and automatic covers. Use `synth.mapper=bsyn`,
`pass.usyn.tmap=native`, `synth.backsynth.repair=false` and a separate
incremental workdir per binary. Request mapped Verilog every time to
exercise the synthesis path even when the sources do not change.
Use the same [ALU change](adaptive_asap7.md) for both binaries. Replace
`io_in2_0[4:0]` on the shift amount with `{1'b0,io_in2_0[3:0]}` in a
private input copy, then rerun the edited source unchanged.

Each row uses a paired start with the old and new optimized binaries
(SHA-256 prefixes `e60cd5b2a847` and `3c48d8cc7198`). The machine was
also running regressions. Use the search counts and trials to compare
work. Wall times are single observations on this shared machine.
Sizing seconds sum the `pass.tmap.size` phases. The driver counts
generator publication separately under `pass.tmap.size_reuse`.

“Direct” counts previously sized generator results copied at publication.
Timing and area come from final unplaced STA, including SRAM macros.
Higher slack is better. These measurements predate the review fix
that includes the resolved virtual fanout limit in each connection
signature. The unit test `ReplayTracksPerNetVirtualFanout` covers
that invalidation case.

| Run | Full / local / replay / direct | Sizing wall s | Sizing CPU s | Synth wall s | WNS ps | TNS ps | Area µm² | Verilog SHA-256 prefix |
|---|---|---:|---:|---:|---:|---:|---:|---|
| Cold control | 19/0/0/0 | 67.38 | 64.72 | 112.50 | -23.55 | -5138.84 | 130551.93 | `0fb4ee824409` |
| Cold reuse | 10/0/1/8 | 34.80 | 33.85 | 81.92 | -23.55 | -5138.84 | 130551.93 | `0fb4ee824409` |
| Shift edit control | 19/0/0/0 | 152.45 | 98.90 | 231.63 | -23.55 | -5139.33 | 130550.19 | `f40d0a381eac` |
| Shift edit reuse | 0/10/1/8 | 36.47 | 26.30 | 107.36 | -12.69 | -846.61 | 130550.03 | `7f471dd5bd24` |
| Unchanged control | 19/0/0/0 | 96.91 | 78.77 | 144.31 | -23.55 | -5139.33 | 130550.19 | `f40d0a381eac` |
| Unchanged reuse | 0/0/11/8 | 11.51 | 6.75 | 72.34 | -12.69 | -846.61 | 130550.03 | `7f471dd5bd24` |

On the edited baseline the mapper hit 53 of 54 definitions. Of 19,397
editable definition cells, 6,819 came from the one changed definition.
The sizer reused 12,578, then opened 2,616 of them on the boundary.
That left 9,435 cells eligible for new choices and reduced the number
of actual trials from 3,658 to 1,596.

The edited result passed full unbounded mapped LEC against the
control (`formal.effort=proof`). Both backward timers reported 2,960
timed endpoints, no loop cuts and no unresolved sinks. The cold results
matched byte for byte. A local search can reach a different valid
solution. The timing gain here is one observation, with no general
guarantee of an improvement.

The first prototype used hierarchical report names. A name collision
elsewhere can add a wrapper prefix to an unchanged cell. The prototype
recognized only 573 reusable cells. The final signatures use definition
names, local cell identities, types, pins and connections. Track crossing
connections separately so a changed producer does not invalidate an
entire consumer.

## PicoRV32 shift edit

Use the same settings with PicoRV32 at 400 ps and restrict both
arithmetic right shifts to `reg_op2[3:0]` in the private input copy.
No automatic multiplier trial ran here.

| Run | Full / local / replay / direct | Sizing wall s | Sizing CPU s | Synth wall s | WNS ps | TNS ps | Area µm² | Verilog SHA-256 prefix |
|---|---|---:|---:|---:|---:|---:|---:|---|
| Cold control | 8/0/0/0 | 12.77 | 7.03 | 53.89 | -124.00 | -8846.51 | 1525.33 | `1bd15f5afeeb` |
| Cold reuse | 7/0/1/0 | 12.32 | 6.83 | 52.61 | -124.00 | -8846.51 | 1525.33 | `1bd15f5afeeb` |
| Shift edit control | 8/0/0/0 | 8.13 | 6.16 | 30.50 | -117.23 | -8638.71 | 1520.01 | `566acda801b6` |
| Shift edit reuse | 0/7/1/0 | 3.67 | 2.54 | 27.88 | -117.23 | -8638.72 | 1520.01 | `ec0adb24305b` |
| Unchanged control | 8/0/0/0 | 6.03 | 5.16 | 22.31 | -112.02 | -8150.30 | 1520.14 | `5db917244401` |
| Unchanged reuse | 0/0/8/0 | 1.27 | 1.26 | 15.68 | -112.02 | -8150.32 | 1520.14 | `c7b755b5f82a` |

The edited baseline reopened 976 changed cells and 36 adjacent cells.
The control and reuse runs matched WNS and area, with a 0.016 ps TNS
loss for reuse. Both edited and unchanged results passed full unbounded
mapped LEC against their respective controls. For the edited PicoRV32
proof we regenerated both mapped databases in separate workdirs and
checked the Verilog hashes against the original measurements.

Both binaries improve on the unchanged PicoRV32 run because the
subsequent Boolean search starts with two saved edits instead of one
and finds another move. The starting WNS and TNS within each binary
are identical for the edit and rerun. Rocket emitted byte-identical
Verilog for the edit and rerun within each binary.

## What still costs time

Every distinct optimization trial still binds the whole design and
checks setup timing. Even an exact replay needs those checks. A separate
PicoRV32 run at 400 ps had no automatic multiplier comparison. With
incremental reuse disabled, the first change alone left it at eight
sizing calls and byte-identical Verilog (17.36 to 17.39 seconds).
The next opportunity is to avoid repeating identical cover competitions
when only a few regions change. Retain coverage checks and the final
independent timing evaluation.
