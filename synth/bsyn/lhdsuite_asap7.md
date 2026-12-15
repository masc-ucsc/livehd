# Three CPU designs with nine-input ASAP7 cells

The [per-run table](lhdsuite_asap7.csv) records the unplaced results, including
intermediate revisions. Higher worst setup slack (WNS) is better.
Total negative slack (TNS) closer to zero is better. All slack is in ps.

## Results with all six nine-input masters

The best measured slack came from `--set synth.mapper=bsyn` with
`--set synth.backsynth.seed=native` on Rocket and Minion, with `--set synth.multiplier=csa` added on BOOM. ABC still
beats BSYN on BOOM with automatic multiplier selection. Minion has
incomplete timing in every run. The default settings remain unchanged.

| Design | ABC WNS | Native USYN WNS | BSYN WNS | BSYN gain vs matched USYN | BSYN TNS | Search s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Minion | −172.36 | −135.95 | −116.43 | 19.52 | −97,074 | 115.72 |
| RocketTile | 62.77 | −20.40 | 110.10 | 130.50 | 0 | 6.74 |
| BoomTile, automatic multiplier | −578.45 | −953.05 | −917.20 | 35.85 | −142,213 | 81.94 |
| BoomTile, carry-save | — | −237.72 | −218.32 | 19.40 | −26,120 | 98.95 |

| Design | ABC wall s | USYN wall s | BSYN wall s | BSYN area change vs USYN (µm²) | Nine-input instances, USYN / BSYN |
| --- | ---: | ---: | ---: | ---: | ---: |
| Minion | 263 | 469 | 871 | +0.25 | 69 / 69 |
| RocketTile | 62 | 34 | 50 | +6.14 | 2 / 2 |
| BoomTile, automatic multiplier | 722 | 401 | 858 | +0.26 | 453 / 453 |
| BoomTile, carry-save | — | 650 | 746 | +0.29 | 453 / 453 |

These are independent runs under variable CPU contention. Use the measured
search time to distinguish backward search from the rest of the flow.
Rocket used v6. Minion and BOOM used v5. The final v6 change extends the
lane search to passing drivers with electrical violations. Rocket reached
such lanes. The other designs had negative slack across the 64-pin search
range. They were not rerun on v6. The v6 regression passed all 4,492 tests
with `bazel test -c opt --config=all --keep_going //...`.

The extra inverting masters changed the cover but left the native USYN
WNS unchanged on all three. ABC emitted no nine-input cells. The timing
wins came from other edits. No BSYN result had an over-limit fanout net.
Electrical violations remain, including 124 on Rocket and 1,749 on BOOM
with carry-save compression. These are pre-placement timing results.

## Method

* The sources were the Verilog file lists at lhdsuite `1fbeee2` for
  `minion/minion_top`, `rocket/RocketTile` and `boom4/BoomTile`.
  Each used its own `synth/constraint.sdc` with a 1000 ps clock. Resolve
  file names relative to the directory containing `verilog/filelist.f`.
  Use the Slang flags `--relax-enum-conversions --allow-use-before-declare`
  on Minion and `-DSYNTHESIS` on the two tiles. This selects the RTL
  constant defaults for their simulation plusarg readers.
* `asap7` means the suite's decompressed RVT FF Liberty (SHA-256 prefix
  `e82bd402c2554ebd`). AO333 and OA333 in strengths x1 and x2 are already
  available. For `nine` I changed only the two `dont_use : true` declarations
  on AOI333xp33 and OAI333xp33 to false in a scratch copy
  (`044efdec00038447`). This experiments with six nine-input masters.
  The original PDK restrictions remain in place. Every mapper was given
  the same file in each comparison.
* Use a fresh workdir per invocation. The common synthesis arguments were
  `--stats --set lhd.incremental=false --set lhd.jobs=6 --set synth.memory=sram
  --set synth.memory.max_bits=257 --set synth.tech_node_nm=7
  --set synth.fanout.audit=true`, plus `synth.liberty`, `synth.sdc` and
  `synth.mapper`. Both native flows selected `pass.usyn.tmap=native`.
  The area cap was disabled. The search still charges spacing for cell
  growth, with 80 timing calls, four rounds and four million Boolean
  credits. Search and signoff can disagree because only the search applies
  the extra area stretch. WNS and TNS in the table come from the final
  LiveHD fast timing report. No placement or routing was run.
* Cell counts and total area include memory macros. The four master counts
  come from driver types in the mapped fanout audit, including repeated
  instances. The search timer reports standard-cell area separately.
  The elapsed times include compilation, mapping, STA and Verilog emission.
  Jobs overlapped on an 18-CPU, 64 GiB host, including regression tests in
  some runs. Time and peak parent RSS are individual observations.
* For correctness, `lhd pass liberty gensim` supplied the logic models.
  `lhd lec --set formal.effort=proof` compared each reported checked BSYN
  graph in `synth/net` with native USYN on the same Liberty and multiplier
  setting. An empty verdict means no proof is claimed. These checks do
  not establish equivalence from the input RTL or across multiplier
  implementations.

## Mapped equivalence

Of the 15 BSYN runs with all six masters, 14 returned `PROVEN-full`
against their matched USYN graphs. The hierarchical BOOM carry-save
check reached 2,389 of 2,392 definitions before running out of budget.
The CSV preserves that first `timeout-budget` verdict in `mapped_lec`.

The carry-save comparison passed in two steps on the same mapped
inputs and Liberty models. For both steps use `lhd lec --set formal.effort=proof`.

1. Select `BoomTile__a_1b9368847944cf20__a_a0ccd43c4946f20d` as
   `--top` with `--set formal.lec.hier=false`. This returned
   `PROVEN-full` for all 28,506 cones in the large changed definition.
2. Select `--top BoomTile` and pass that exact definition to `--trust`.
   The parent run returned `PROVEN-full` for the other 2,391 definitions
   conditional on the one definition proved in step 1. The two runs
   together cover all 2,392 definitions.

I isolated both edits in the emitted carry-save Verilog. One replaces
an AO22 followed by an AND2. The other bypasses a buffer. After replacing
the two output nets at all their uses, removing the replaced logic and
accounting for one moved wire declaration, the remaining text matched
byte for byte. I checked the extracted cells with their actual Liberty
functions on all 64 combinations of the six boundary inputs. I also ran
`lhd lec` on the extracted pair with the generated cell models. Both
outputs were proven equivalent (`PROVEN-full` on the two cones).

## Search changes

The original optimized executable on LiveHD `b70ab0875` plus local changes
(`lhd`, SHA-256 prefix `7ae6a2f71b8a2822`) reproduced ordinary native USYN's
emitted netlist digest on each of the three designs. It made no edits.
The ABC and USYN controls used that executable. The following revisions
are cumulative.

* `v2` (`5982d063a3061edb`) exposes siblings of a traced term in the same
  cut. A single path through AND3 → OR3 misses the two other products
  needed for AO333. A regression forces the four-cell cone to become one
  physical master. All 512 input assignments must agree. Real-design
  counts include the grouped cuts already used by native mapping.
* This revision also compares pre-existing electrical excess at matched
  spacing. On Rocket, adding one load split improved WNS by 11 ps and
  left 196 electrical violations, but stretching unrelated wires raised
  aggregate excess by 0.01463. The old check rejected it before looking
  at a fair control. The revised check still rejects an increased
  violation count, fanout excess or worse aggregate excess than the
  matched control. A control that adds violations supplies no allowance.
  Strict mode retains the original absolute guard.
* `v3` (`728654ae93d31115`) can duplicate a unary input stage when an
  additional reader on a shared term would exceed fanout. The new
  upstream load participates in the same timing and fanout checks.
* `v4` (`65a84fa50cc24384`) checks loaded drive alternatives along the
  entire worst path before recursive factoring. It tries a late-input
  decomposition across four compatible AO21 or OA21 stages and gives
  other roots a chance after the first two proposals for a root.
* `v5` (`d151b3c1af87e136`) tries a single joint change to up to 16
  similar unary drivers among the first 64 endpoint pins. A single
  stronger inverter on Rocket's SRAM address path improved TNS but
  left other lanes at the same WNS before wire stretch. The joint
  trial improved every tied lane. It is charged as one trial and each
  installed definition change is counted separately.
* `v6` (`15b2c6e8937a3fc3`) also admits passing lanes in that group
  when their endpoint driver has an electrical violation. This was the
  only code change from v5. The original growth, area, setup, hold and
  electrical checks apply to the group as a whole. Each replayed edit
  must still bind correctly and the assembled mapping must pass timing.

## What changed on the critical paths

**RocketTile.** A stronger inverter on one address bit reduced TNS from
−365.22 to −285.22 but moved worst slack from −20.399 to −20.465 ps with
spacing. Eight endpoint pins tied at that worst arrival. The v5 group of
seven failing drivers, followed by a logic change, reached +25.39 ps at
signoff. When all 12 electrically overloaded lanes could compete together,
the first trial reached +94.42 ps under area stretch. A subsequent logic
change brought signoff WNS to +110.10 ps. Search-time electrical violations
fell from 196 to 124. Standard-cell area grew from 2,684.09 to 2,690.23 µm².
A limit on the number of individual copies would have missed this solution.

**Minion.** The timer reports 12 unmapped logic nodes, 716 unresolved
sinks and 1,959 loop cuts with the six-master library. The seed times
50,778 of 56,800 endpoints. Treat the slack differences as partial coverage.
There is no valid whole-design frequency estimate. Enabling the two weak
inverting masters left native USYN WNS unchanged but made TNS worse
(−92,510 to −104,277 ps). Keep the library choice explicit.

ABC had four unmapped logic nodes, 155 unresolved sinks and 1,272 loop
cuts, so its TNS cannot be compared directly to the two native runs.
With native mapping, the two winning splits included one upstream copy.
Their total standard-cell area cost was 0.25 µm².

**BoomTile.** The default multiplier dominated a 263-point path, including
a long sequence of OA21 stages. On the isolated `PipelinedMultiplier`
from `boom4/exe/verilog` with the tile SDC and backward search disabled,
`synth.multiplier=tdm` reached −864.80 ps WNS and −31,491 ps TNS
(255 path points, 351 s). With `synth.multiplier=csa` it reached
+89.27 ps and zero TNS (85 points, 63 s). The former ran four USYN
mapping attempts in the automatic cover selection. This comparison
includes the cost of that search. The explicit carry-save setting changes
how the partial products are reduced before backward synthesis.

On the full tile, changing only the multiplier setting improved USYN WNS
by 715.33 ps. Backward synthesis then recovered another 19.40 ps and
reduced the magnitude of TNS by 23.6%. The worst endpoint moved to the
instruction cache address pipeline. With automatic multiplication, the
four-stage lookahead and a split recovered 35.85 ps and the worst endpoint
remained multiplier result bit 63. Compare arithmetic seeds before
increasing the local search budget.
