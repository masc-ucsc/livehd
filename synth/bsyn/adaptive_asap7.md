# How much search is useful after replay?

BSYN automatically tries adaptive replay when a named incremental workdir
has a compatible edit journal. Use `synth.backsynth.replay=resume` to spend
the full budget looking for additional slack or `off` to reproduce the
original search control. Both adaptive and resume verify the edits and
search on the current graph.

When the verified replay matches the saved timing signature, spend a
quarter of the **remaining** calls, rounded down. Reserve enough for
pricing, one trial, two spacing controls, retrace and publication when
the configured limit permits it. All calls still count against that
limit. A stale or rejected transaction, changed path, reduced WNS,
changed constraints, changed repair status or a coverage mismatch
keeps the full budget. The decision happens once, after replay.

## First edit after cold synthesis

[Per-run data](adaptive_asap7.csv) includes all cold and edited netlists
by SHA-256. The first comparison holds the seed fixed with
`synth.covers=false` and `synth.backsynth.generator=off`. Each policy got
a separate workdir and a cold search with replay disabled. The next run
changed the RTL and selected the indicated replay policy. These are
final unplaced setup slacks in ps. Higher is better.

| Design, partition and seed | Off | Only | Adaptive | Resume | Adaptive calls | Replayed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 coarse clean | −116.79 | −116.79 | −111.49 | −104.82 | 20 | 2 |
| PicoRV32 coarse balanced | −160.25 | −160.25 | −159.66 | −155.52 | 24 | 2 |
| PicoRV32 auto clean | −116.79 | −123.91 | −116.79 | −116.79 | 80 | 0 |
| Rocket coarse clean | −58.95 | −58.95 | −58.36 | −56.48 | 24 | 2 |

The three coarse runs recovered all edits and the previous worst setup
path. Relative to off, adaptive also improved TNS by 152.38, 26.64 and
4.67 ps respectively. Each added less than 0.18 µm² of final area.
On auto clean the journal for the new seed was empty. Keeping the full
budget recovered 7.12 ps that a fixed short search had lost in the
[earlier experiment](repair_asap7.md#use-replay-to-choose-the-next-budget).

| Design, partition and seed | Cold s | Adaptive s | Resume s | BSYN phase adaptive / resume s |
| --- | ---: | ---: | ---: | ---: |
| PicoRV32 coarse clean | 10.77 | 7.48 | 9.40 | 2.61 / 4.62 |
| PicoRV32 coarse balanced | 9.83 | 6.76 | 8.35 | 2.39 / 4.09 |
| PicoRV32 auto clean | 9.09 | 8.74 | 8.80 | 3.97 / 3.96 |
| Rocket coarse clean | 27.25 | 24.82 | 31.86 | 4.81 / 10.25 |

Times are medians of three edited runs per mode and twelve cold runs per
row. All four policies ran together with rotated launch order.
Other jobs overlapped, so compare calls
and the paired times before interpreting small wall differences. Each
row and policy produced the same Verilog on every repetition. All four
adaptive results passed full mapped LEC against the edited off controls.
The RTL edit itself changes behavior. LEC used the matching edited design
on both sides and Liberty-generated cell models.

## With covers and timing-driven generator selection

The CSV series `defaults` starts from coarse balanced and lets the
ordinary competition choose the mapping. These are single paired runs.
The fixed-seed experiment above isolates window search. Rebuilding the
cover candidates here costs much more than replay.

On PicoRV32 the competition chose clean. Adaptive restored one edit and
used 37 of 38 calls. It reached −117.23 ps WNS and −8,638.71 ps TNS in
21.86 s. Off reached −124.00 ps and −8,852.72 ps in 23.25 s. Full resume
reached −116.79 ps and −7,896.35 ps in 23.20 s using 79 calls.

Rocket chose the reversed shifter. The edit invalidated its one cached
transaction. Adaptive reported `partial`, spent all 80 calls and emitted
the same Verilog as off and resume. All three reached −23.55 ps WNS
and −5,139.33 ps TNS in 203–204 s. Both designs passed full mapped LEC
against their edited off controls. With the fixed-seed results that
makes six proofs. These runs used the build before the change to how
the driver reports a refused generated memory cover. Neither design
encountered that refusal.

### Automatic replay check

Repeated the 400 ps PicoRV32 edit in three separate workdirs on optimized
build `c86bd3314fa5ac66`. The only policy change was omitting the replay
setting, setting it to `adaptive`, or setting it to `off` for both runs.
All three cold netlists matched byte for byte. After the edit, automatic
and explicit adaptive replay emitted identical Verilog and used 37 calls.
The automatic result passed full mapped LEC against the 79-call off control.
Final WNS improved from −124.00 to −117.23 ps and TNS from −8,852.72 to
−8,638.71 ps. Area grew by 0.175 µm². The single concurrent runs took
28.70 s for automatic, 28.65 s for explicit adaptive and 30.57 s for off.

## Budget controls

An earlier build (`84532d1bb4259b3f`) took a quarter of the **total**
calls subject to the same minimum reserve. With covers enabled on
PicoRV32 this left only two trials. Both failed. Raising the total cap
on resume to 40, 48 or 56 gave the same −117.23 ps. Taking a quarter
after replay recovers that result without a design-specific call count.
On the three stable fixed-seed cases the earlier rule used 17–20 calls
and produced the same netlists as the current rule.

Another trial retraced immediately after the first improving edit when
the budget could fit a further round. Two netlists were identical.
PicoRV32 coarse clean improved WNS by less than 0.01 ps and lost 29.30 ps
TNS. Keep comparing candidates within the round.

## Conditions

Optimized macOS arm64 build `d1e377f69f02865a` and lhdsuite revision
`1fbeee220428940ae0507e0eb2d6dd4fffe71bdb`. Use the Verilog filelist and
SDC for each design, with a 400 ps period for PicoRV32 and 800 ps for
Rocket. In a private input copy, restrict the two arithmetic right shifts
in PicoRV32 to `reg_op2[3:0]`. In Rocket's ALU zero the top bit of the
five-bit shift amount, keeping `io_in2_0[3:0]`. Coarse uses the protected
1k partition. Auto uses the larger partition.

ASAP7 nine-input Liberty SHA-256 prefix `044efdec00038447`, 7 nm wire
model, virtual buffers, BSYN mapper, native tmap, fanout audit, SRAM
threshold 257 bits, four jobs, 5% critical band and no area ceiling.
All policies have 80 calls, four rounds and 4,000,000 work credits.
Cold and edited runs use the same binary. The CSV separates the BSYN
timer's estimates from the final STA report, which includes macros in
area. No placement or routing was run.
