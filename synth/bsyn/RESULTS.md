# Backward synthesis evaluation

BSYN is opt-in. A setup improvement in the fast timer is a search result.
The independent OpenSTA run on an emitted netlist and the placed runs below
answer different questions. Positive WNS is better. Smaller minimum period
is better. Times are in ps unless a column says otherwise.

The later [three-core ASAP7 evaluation](lhdsuite_asap7.md) covers changes
after this tracker sweep. Its timings and revision labels are independent
of the lhdtrack measurements below.

The [BOOM multiplier experiment](generator_asap7.md) separates timing-driven
generator selection from the subsequent BSYN window search. The
[virtual buffer experiment](virtual_buffers_asap7.md) repeats it with
electrical overruns treated as diagnostics and data trees deferred to placement.

## Incremental cross-color checks

These checks used the cross-color changes on LiveHD `75502f88e`. The
[two-color regression](cross_color_smoke.py) maps two cascaded NANDs into
one three-input master. It checks byte-identical warm Verilog, changes each
side separately and requires the other side to hit both logical and mapped
caches. Each result is checked against its compiled source with `lhd lec`.

Additional small Pyrope runs used the same two-NAND shape with a
three-input Liberty cell implementing `(A B) + C'`.

* With each of `seed=balanced` and `seed=clean`, BSYN installed one
  crossing. Warm replay produced identical Verilog and each warm
  result returned `PROVEN-full` against the compiled source.
* With the intermediate value also driving a top-level output, the record
  marked the producer as read and the consumer as written. The original
  NAND still drove the extra output. Warm replay preserved both outputs
  and returned `PROVEN-full`.
* With two independent pairs A→B and C→D, the cold run installed two
  crossings. Replacing A's NAND with XOR made A miss and B, C and D hit.
  Replay skipped A→B and applied C→D without a search. The assembled
  result returned `PROVEN-full`.

The [nested and packed crossing runs](cross_color_asap7.md#nested-and-packed-crossings)
found one winning memory-control edit on fine PicoRV32. Final setup
slack rose from +261.215 to +264.086 ps. The three edits replayed
byte for byte and the stitched netlist passed full mapped equivalence.
All four default partitions retained the earlier Verilog.

The original scalar [four-core ASAP7 comparison](cross_color_asap7.md) isolates the
effect of crossing. Minion, PicoRV32, BOOM and Rocket all produced
byte-identical Verilog with crossing enabled and disabled. All 20 edits
were local. Finer partitions exposed some eligible windows on PicoRV32
but no crossing was accepted. The synthetic cases above exercise the
actual boundary transformation and cache invalidation.

## Final comparison

The later [mascm1 loss analysis](tracker_losses.md) isolates the effects
of synthesis constraints, output load and native peephole rewriting in
the published tracker. It covers the 74 configurations that lost to
USYN, with different inputs and settings from the full sweep below.

**Keep USYN as the default.** BSYN improved unplaced frequency on average.
It took longer, and the matched routed medians did not improve.

The [full timing table](asap7_sweep.csv) compares the three mappers with the
same optimized binary (SHA-256 prefix `7ae6a2f71b8a2822`, local changes on
`b70ab0875`). The 195 Verilog configuration slots came from lhdtrack. The
three mappers each synthesized 190. OpenSTA supplied a positive minimum
period for the same 184. BSYN was fastest or tied for fastest on 122.
Every timed row had matching source, Liberty and SDC digests across arms.
The [tracker protocol](#tracker-protocol) below describes the inputs,
timing metric and scratch harness.

| Control | BSYN wins / ties / losses | Frequency ratio | Area ratio | Median wall s | Median parent MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| ABC | 119 / 8 / 57 | 1.0830 | 0.9332 | 2.617 | 413.6 |
| USYN + native | 131 / 44 / 9 | 1.0342 | 1.0275 | 3.766 | 345.6 |
| BSYN | — | 1 | 1 | 4.451 | 350.2 |

Ratios are paired geometric means of BSYN divided by the named control,
using reciprocal period for frequency. The time and memory medians describe
the named row. The BSYN search itself took a median 0.638 s. Its 374 commits
included 37 reader splits, seven with an upstream copy. No physical
two-output master won. A budget was exhausted on 130 configurations.
At the same call limit the final build beat the prior native-seed build on
77 periods, tied on 101 and lost on six (frequency ratio 1.0076).
The remaining losses to ordinary USYN are worth investigating before
raising budgets. The largest period regression was 13.02% on
`br_ram_addr_decoder` (`dw32_d32_ed0_s0_t4`).

**Proof scope.** Full mapped-to-mapped `lhd lec` passed against ordinary
USYN for all 190 BSYN configurations. The 184 timed pairs were proven in
the preceding sweeps. Their exact netlist digests were checked against the
final three-arm rerun. The other six were proven on that rerun. The
[16-design panel](asap7_panel.csv) also checks RTL against each of the
three mappers under both load models. All 96 rows have an unbounded proof
from at least one solver. An early prototype's separate RTL proof queue
was stopped after its synthesis sweep. No incomplete proof is counted.

* OpenSTA found no positive path on `br_cdc_bit_toggle`,
  `br_flow_fork_lockstep`, `br_flow_join_lockstep`, `br_misc_tieoff_one`
  or `br_misc_tieoff_zero`. The `cpu` case preserved native state and
  had no whole-design mapped timing.
* No SDC was available for `br_amba_pkg`, `br_cdc_pkg`, `br_lfsr_taps`
  and `br_misc_unused`. The behavioral mock
  `br_mux_bin_structured_gates_mock` prohibits synthesis. The tracker
  skipped all three arms on these five cases.

## What changed during evaluation

1. The balanced blast gave a cheap first cover, but missed reductions that
   the full USYN flow had already found. On Ibex the difference was over
   1 ns. Keep that seed as an ablation.
2. Starting from USYN logic with native peepholes disabled made individual
   cells easy to identify. It also discarded useful mapping decisions. The
   current native seed keeps peepholes, reconstructs missing Boolean roots,
   and starts search from the ordinary control.
3. The first native runs often exhausted the timer budget in two rounds.
   The revised search avoids duplicate spacing controls when the incumbent
   is still the seed. A trial that cannot outrank the current winner can
   still propose its upstream copy. Unplaced complementary reader sets
   with all readers movable exchange two identical cells, so one root trial
   suffices. Both upstream orientations remain eligible.

## Fixed-cover ablation

ASAP7, no placement, explicit SDC, fanout audit, covers disabled, no maximum
area. Each search allowed 80 timing calls including controls, four rounds
and four million Boolean work credits. These are **development runs** on
the initial version. Each search column starts from the same USYN seed
without peepholes. The ordinary USYN column includes them. The [detailed rows](fixed_cover.csv) give area, timing, wall time, parent RSS, buffers, fanout audit and
search counters. A path point in the report is not a logic level.

| Design | ABC | Ordinary USYN | Balanced | USYN seed | Sharing | Split | Upstream |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 | 1.80 | -18.29 | -79.46 | -27.44 | -24.24* | -21.91 | -20.61 |
| Ibex | -108.37 | -11.92 | -1505.81 | -15.61 | -14.70 | -14.70 | -14.70 |
| SHA3 | 55.50 | -29.72 | -311.61 | -26.29 | -26.29 | -25.71 | -26.11 |
| Dino (flat) | -289.94 | -188.97 | -152.95 | -158.44 | -158.44 | -158.44 | -158.44 |
| Select32 | 34.15 | 51.10 | 38.24 | 51.10 | 51.10 | 51.10 | 51.10 |
| Shift32 | 5.35 | 79.68 | 63.57 | 79.68 | 79.72 | 79.72 | 79.72 |

\* PicoRV32 sharing produced a timing report and failed while saving an
edit without a canonical support. Exclude this row from wins. Cache writes
now decline to persist an incompletely bound edit. A failed write is
diagnosed and the verified mapping remains usable. The follow-up fixed
the observed binding loss by following unary distribution stages inserted
after mapping back to a named consumer. In a fresh sharing-only run, both
edits were stored and replayed. WNS went from −27.440 to −10.380, TNS from
−613.981 to −47.831 and hold WNS from 17.383 to 17.383. Both measurements
covered 717 of 751 endpoints with zero electrical, loop, unresolved-sink
or fanout violations. The search budget changes between versions mean
the larger gain cannot be attributed to the binding fix.

On Minion with 14 SRAMs, the native-seed run (binary prefix
`c498289fce84d0da`) kept all 470,633 cells. It rejected 26 trials, used 77
timer calls and took 845 s in backward search out of 2,505 s wall time
under contention. Both ordinary USYN and the native seed reported WNS
−121.170 and TNS −90,047.625 at signoff. Both reported 12 unmapped logic
nodes, 716 unresolved sinks and 1,954 loop cuts. Coverage held steady but
timing remains approximate. The no-peephole development seed had 738
unresolved sinks and 1,961 cuts. The native result passed full hierarchical
mapped-to-mapped LEC against ordinary USYN. This comparison does not
establish equivalence to the original RTL.

The later native seed on PicoRV32 starts at −18.292 WNS, −380.158 TNS.
Two reader splits reach −11.407 WNS and −150.798 TNS. The standard-cell
area in the search timer goes from 778.9073 to 779.2135 µm². This excludes
macros. All 80 calls were spent, including 32 journal trials with two
successful rebuild comparisons. Neither split required an upstream copy.
The follow-up audit recorded 717 of 751 endpoints timed on both sides,
hold WNS 17.383 → 17.389 and no electrical or fanout violations.

### Final native-seed check

The final binary (prefix `7ae6a2f71b8a2822`) defers building the per-driver
load dictionary until a trial can win. The timer still sees every load.
It indexes the requested cone and readers during installation. A rerun of
both PicoRV32 modes and Shift32 emitted byte-identical Verilog to the prior
build. Backward-process CPU time for native PicoRV32 went from 4.84 s to
4.77 s. These measurements do not demonstrate a large speedup.

These are post-emission unplaced STA results. They can differ slightly
from the optimization timer because its wire model scales with the change
in net standard-cell area. The native rows in the CSV include the last
search audit. The earlier version did not emit that audit. Each upstream
result below passed full mapped-to-mapped LEC against ordinary USYN.

| Design | Ordinary USYN WNS | BSYN WNS | BSYN TNS | Selected change |
| --- | ---: | ---: | ---: | --- |
| PicoRV32 | −18.292 | −11.402 | −150.64 | Two splits |
| Ibex | −11.918 | −6.957 | −440.50 | Two splits |
| SHA3 | −29.721 | −28.641 | −30,599.62 | Two splits |
| Dino | −188.972 | −188.972 | −23,064.23 | Unchanged |
| Shift32 | 79.682 | 80.045 | 0 | Two replacements |
| Select32 | 51.102 | 51.102 | 0 | One replacement |

For PicoRV32, native sharing alone returned the seed, and allowing splits
without upstream copies already achieved the full gain. SHA3 sharing alone
reached −29.520. These examples support targeting reader sets before
increasing the depth of the duplication search.

## Placement

Shift32, fixed covers, identical settings, GP seeds 1091 through 1094.
All 32 [layout runs](layouts.csv) across both designs completed with
zero guide overflow tracks, unrouted nets, verified opens and shorts. The following values are final reported WNS.

| Mapping | 1091 | 1092 | 1093 | 1094 | Median |
| --- | ---: | ---: | ---: | ---: | ---: |
| Ordinary USYN | 19.25 | 38.88 | 20.39 | 20.36 | 20.38 |
| USYN seed without peepholes | 13.13 | 20.93 | 44.70 | 18.22 | 19.57 |
| Same seed with upstream search | 6.70 | 6.44 | 33.78 | 40.73 | 20.24 |
| Final native-seed BSYN | 17.50 | 18.61 | 25.40 | 21.73 | 20.17 |

PicoRV32 with the same protocol and seed order gave these results.

| Mapping | 1091 | 1092 | 1093 | 1094 | Median |
| --- | ---: | ---: | ---: | ---: | ---: |
| Ordinary USYN | −190.75 | −177.27 | −158.52 | −165.41 | −171.34 |
| USYN seed without peepholes | −197.90 | −170.93 | −200.70 | −199.70 | −198.80 |
| Same seed with upstream search | −205.43 | −202.88 | −215.23 | −208.25 | −206.84 |
| Final native-seed BSYN | −192.50 | −164.82 | −189.96 | −193.48 | −191.23 |

The controls used the earlier fixed-cover binary. Final BSYN used the
revised binary. All runs used matching inputs, flags and seeds within each
design. Placement ran again on each mapping. Seed 1092 was the only
PicoRV32 win against ordinary USYN. Median PicoRV32 TNS was −13,765.77
with final BSYN and −12,334.28 with ordinary USYN.

Placement variation exceeds the unplaced gains on both designs.
A separate prior-DEF feedback experiment tried 26 candidates on each of
the four Shift32 placements and accepted none. These tests do not establish
a routed improvement. The DEF input is a second invocation, so the result
also does not measure in-place optimization during global placement.

## Tracker protocol

The Verilog evaluation uses a scratch copy of lhdtrack and separate staged
LiveHD binaries. The original worktree and its ledger are untouched. The
local tracker was missing its staged prerequisites. The scratch runs used
a local ASAP7 Liberty (digest prefix `fff31e3629f2d160`), Yosys and OpenSTA.
The tracker adapters add a third mapper and pass the same test SDC into all
three invocations. SAT optimization and incremental reuse are disabled.
The native technology provider is selected for USYN and BSYN. Covers are
automatic. No area limit or placement is used.

Only compare complete, positive OpenSTA minimum periods with identical
source, SDC and Liberty hashes. A win is a strictly shorter period on the
same configuration. The tracker field named `opensta_ns` carries the
report's explicit `time_unit`, here ps. The geometric ratio of control
period to BSYN period is the frequency ratio. Area uses the normalized
netlist. Wall time covers the synthesis invocation including compilation.
RSS is for the parent. Overlapping builds, proofs and benchmarks mean these
times measure workload cost under contention. They are unsuitable for
small performance claims. Proof results apply only to matching emitted
netlist hashes. A timeout is inconclusive. This is an exploratory Verilog
comparison, separate from the tracker's published results.

## Reuse and equivalence

The revised native search and two full command reruns with
`synth.backsynth.replay=only` used the same incremental workdir and binary
for each design. The results below include compilation and mapping time.
A bare workdir replay would skip the work being measured.

| Design | Cold s | Warm 1 s | Warm 2 s | Calls cold → warm | WNS seed → selected | TNS seed → selected |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 | 132.50 | 62.35 | 64.29 | 80 → 6 | −18.292 → −11.407 | −380.158 → −150.798 |
| Shift32 | 62.20 | 34.16 | 35.03 | 78 → 6 | 79.682 → 80.032 | 0 → 0 |

Each rerun installed two transactions, performed zero search trials and
reproduced WNS, TNS and area. PicoRV32 mapped-to-mapped LEC against ordinary
USYN reported `PROVEN-full`. An earlier comparison to the original PicoRV32
RTL exhausted the proof budget. Its status remains inconclusive. The
balanced PicoRV32 seed check covered 681 output bits and 610 next-state bits.
The Shift32 balanced mapping and its sharing edit each passed full RTL LEC.
The CLI smoke test proves a falling-edge ALU against its RTL after replay.

A separate two-color regression changes one color's structure, then tests a
different case with a 50 ps input delay moved between pins. The latter
invalidates a previously useful pin assignment. Full replay rolls back.
The recovery run drops that color and keeps a 2 ps improvement in the other
color at the original total area. These checks are in
[backsynth_test.cpp](backsynth_test.cpp).

### Reproducing the comparisons

The per-test invocation below illustrates the settings for `add/bw8`.
Use each test's own top, filelist, SDC, delay target, defines and parameter
overrides. Run the three arms in separate clean directories. The tracker
also normalizes the emission for OpenSTA. The native timer's WNS does
not substitute for that calculation.

```sh
lhd --set lhd.incremental=false synth --reader slang --top add \
  --emit-dir lg:netlist --workdir W --result-json synth.json --stats \
  --set synth.mapper=bsyn --set synth.backsynth.seed=native --set synth.liberty="$LIB" --set synth.delay=400 \
  --set pass.usyn.tmap=native --set pass.satopt=false --set synth.sdc="$SDC" \
  -- -F "$FILELIST" -DSYNTHESIS -DBR_PPA_SYNTHESIS
```

Use `synth.mapper=abc` and `synth.mapper=usyn` for the controls. The
ideal-wire sensitivity check additionally sets `synth.wire_rc=0` and
`synth.io_load=0` on **all three arms**. These options change the starting
cover too. The experiment cannot isolate the wire effect from the load
effect. Keep both automatic for ordinary use.

### Matched development panel

Using the revised budget policy (binary prefix `f28ecca0fdf2d33d`), all
16 configurations produced a complete timing comparison. This panel
includes earlier regressions deliberately. It is not a random sample.
Each BSYN run used the native seed, the upstream search and automatic RC.

| Control | BSYN wins / ties / losses | Frequency ratio | BSYN area / control | Median wall s, control | Median wall s, BSYN |
| --- | --- | ---: | ---: | ---: | ---: |
| ABC | 12 / 0 / 4 | 1.112 | 0.963 | 17.62 | 23.40 |
| USYN + native | 10 / 3 / 3 | 1.036 | 1.028 | 19.03 | 23.40 |

Eleven searches exhausted a budget. All 34 accepted edits on this panel
were local replacements. There were no accepted splits or two-output
masters on these 16 cases. The PicoRV32 result above exercises replication.
The three period regressions relative to USYN were `br_enc_onehot2bin`,
`br_amba_axi_timing_slice` and `br_cdc_reg`. The encoder is particularly
instructive. Internal WNS improved by 27.11 while the independent period
grew from 79.60 to 89.43. On the ideal settings the encoder's period
dropped to 71.14. This motivates checking the intended load model before
allowing large pin or drive changes.


In the ideal-wire sensitivity check, BSYN beat ABC on 13 of 16 and
beat USYN on 12 with four ties. The frequency ratios were 1.131 against
ABC and 1.062 against USYN. Relative to its own automatic settings,
BSYN's ratio was 1.015. The first eight included all three observed USYN
losses. The other eight yielded five wins and three ties against USYN.
Use the [panel rows](asap7_panel.csv) for individual designs, stage
limits and verdicts. Each digest is abbreviated to 16 hex digits. The
source column hashes the sorted list of input digests so machine-specific
paths are omitted.

All 16 automatic BSYN netlists had an unbounded proof. The native solver
reported 14 full proofs, a timeout on `br_apb_demux` and a bound of six
on `br_delay_shift_reg`. Independent Yosys proved those two and 12 others.
It timed out on `br_amba_axi_shrinker` and `br_arb_weighted_lru`. The
ideal BSYN netlists had 15 full native proofs and one bounded result,
which had an independent proof. Matching hashes permit reuse of a proof
when two experiments emitted exactly the same netlist.

## Regression

`bazel test -c opt --config=all //...` reported 4,492 passes on the final
sources. Under concurrent benchmark load the first run on those sources
failed a scaling ratio in `//upass/runner:loop_roll_linear_inv`. The repeat
reran that test, reusing the other passes. No threshold was changed.
