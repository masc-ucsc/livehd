# Repair a rejected mapping or spend the calls on its successor?

The `synth.backsynth.repair` option measured here was removed: no automatic run of the CPU pairs used it.

**Try repair after the ordinary cover competition. Keep it opt-in.**
One local edit unlocked a 55.77 ps improvement in final setup slack on a
16-bit multiply/XOR datapath. Most attempts consumed calls that the
ordinary search could have used. The [CPU pairs](#cpu-repair-comparison)
produced identical netlists with repair on and off. The
[adaptive replay experiment](adaptive_asap7.md) saved calls on incremental
PicoRV32 and Rocket edits.

## Repair

Use `--set synth.mapper=bsyn --set synth.backsynth.repair=true` with a
Liberty library, SDC and the ordinary cover competition enabled. Leave
`synth.backsynth.rounds` positive. For the first experiment, only ordinary
area-scaled covers qualify. Generator retries, nominal-wire ware trials
and rejected window edits have different publication paths.

1. Keep one faster rejected graph and the names of all setup blockers.
   Recheck every other guard, including hold and coverage, before saving it.
2. Finish the ordinary competition. Skip repair if the rejected graph
   no longer beats the winner on WNS or has worse TNS. This avoided
   spending calls on a repairable multiply-add that lost to the subsequent
   Dadda plus prefix cover.
3. Rebind the rejected graph, trace the failing endpoint paths and try
   one local truth-checked edit at a time. Each probe starts from the same
   graph. Stop at the first candidate that beats the ordinary winner on
   WNS, preserves its TNS and passes the original acceptance test against
   the baseline, including a fresh spacing control when needed.
4. Reconstruct the edit on the selected mapping before window search.
   The full timing snapshot must match. Replay reconstructs that seed
   before applying its window journal.

The experiment spends at most one eighth of the configured calls and
one eighth of the work credits, leaving room for the remapped seed check.
Both come out of the ordinary budgets. `qor.bsyn.repair_calls` is included
in `cover_calls` and `calls`. `repaired` identifies a winning repair.
Retaining the rejected graph increases peak storage by up to one candidate
between trials. No peak memory comparison was made.

### Measurements

[Screen and matched pairs](repair_asap7.csv). For unsigned inputs a,b,c,d
of width W, assign a 2W-bit p to output y and a W-bit expression to output z.
Use ordinary Verilog assignment width rules.

| Operation | p | z |
| --- | --- | --- |
| mac | a*b+c | p^d |
| dot | a*b+c*d | p^b |
| sum | a+b+c+d | p^b |
| product | (a+b)*c | p^d |
| mix | (a*b)^(c+d) | p+c |

Cross W = 8, 12, 16 with 200, 400, 600 ps virtual clocks and zero
input/output delays. These are generated microbenchmarks. The initial
45 runs produced 10 setup rejections in nine configurations. Rerun
those nine with repair off and on in the same binary. Five spent repair
calls, one succeeded. Four spent zero. All nine held or improved final
WNS. Two dot products lost 0.55 and 1.18 ps of TNS and two cases grew
by about 0.175 µm². A failed repair still changes how many ordinary trials
can run. The comparison measures that opportunity cost.

| mix, 16 bits, 200 ps | WNS ps | TNS ps | Area µm² | Total calls | Repair calls | Wall s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Off | −233.02 | −6,324.11 | 180.91 | 79 | 0 | 8.09 |
| On | −177.25 | −4,499.63 | 167.89 | 79 | 4 | 7.73 |

The original Dadda candidate broke setup at z[2] by 9.78 ps. Its repaired
seed reached −175.00 ps on the search timer. Final STA uses its own
nominal spacing. Full mapped LEC passed between the repaired result and
the same Dadda generator with zero window rounds. A separate proof
against the ordinary clean winner timed out at 90 seconds, leaving that
cross-generator comparison open. With incremental reuse enabled,
`replay=only` reproduced the repaired result byte for byte (79 to 26 calls).

## CPU repair comparison

[Paired measurements](repair_suite_asap7.csv) use one optimized arm64
binary (`b9ec2ab8732e9a55`), the same ASAP7 library and wire model as the
arithmetic study, four jobs per invocation and incremental reuse disabled.
Use the lhdsuite filelists and SDCs at revision
`1fbeee220428940ae0507e0eb2d6dd4fffe71bdb`, with the periods shown below.
Use BSYN with balanced seed, native tmap, automatic covers, timing-driven
generators, virtual buffers, fanout audit and SRAM threshold 257. Only
the repair flag differs within each pair. Times are single observations
on a shared machine. Compare the emitted Verilog, timing and calls first.
All six pairs emitted byte-identical Verilog within the pair and matched
on final WNS, TNS and area. No automatic CPU run spent a repair call.

| Design | Period ps | Selected cover | Final WNS ps | Repair calls | Off / on wall s |
| --- | ---: | --- | ---: | ---: | ---: |
| PicoRV32 | 1,000 | base | +320.62 | 0 | 10.56 / 10.62 |
| PicoRV32 | 400 | clean | −124.00 | 0 | 22.10 / 21.94 |
| Rocket | 800 | reverse | −23.55 | 0 | 121.94 / 122.02 |
| Minion | 1,000 | base | −451.75 (partial) | 0 | 818.80 / 817.35 |
| BOOM | 1,000 | Dadda plus prefix | −212.73 | 0 | 1,088.69 / 1,087.36 |
| Rocket, fixed log shifter | 800 | Dadda | −35.41 | 8 | 86.08 / 86.21 |

* PicoRV32 passed its original clock. At 400 ps the clean mapping won
  outright. Neither run had an eligible rejected mapping.
* Rocket's clean mapping improved the baseline but moved a divide
  remainder endpoint from +7.27 to −19.25 ps. A later reversed shifter
  beat its WNS, so there was no reason to repair it. The separate
  `synth.barrel=log` control removed that winner. Repair spent eight
  calls, reducing ordinary trials from 25 to 21 under the same 79 calls.
  No repair passed and the emitted Verilog stayed identical.
* Minion's clean cover appeared to improve WNS from −488 to −191 ps, but
  its endpoint count differed. This fails the coverage guard before any
  setup repair. The selected mapping timed 52,373 of 57,248 endpoints
  with 2,908 loop cuts and 220 unresolved sinks. The cell models were
  incomplete. The reported WNS cannot establish whole-design frequency.
* BOOM's timing-driven multiplier trial improved WNS from −865.38 to
  −272.10 ps before the cover competition. Dadda plus prefix then reached
  −225.13 ps on the search timer, ahead of the rejected clean cover at
  −230.53 ps. Ordinary window search installed a split. Both runs timed
  61,078 of 61,170 endpoints with complete cell models and constraints,
  zero loop cuts and zero unresolved sinks.

The first runs on Minion and BOOM exposed a separate problem. A generated
memory remained unbound in an optional ware cover. Its diagnostic made
the whole command fail even though the cover had been discarded. An
optional direct mapping can now return a refusal to its private caller.
Required mappings still report an error, and the unbound graph is never
used. The benchmark table uses the reruns. The reason that generated
memory failed to bind remains open.

As a positive control the same binary reproduced the arithmetic mix
result exactly, including both netlist hashes. Four repair calls improved
WNS by 55.77 ps. Full mapped LEC against the Dadda control passed again.

## Partition and seed

[All 33 PicoRV32 runs](seed_partition_asap7.csv). Use the
previous shift edit, SRAM threshold
257, six jobs and a 400 ps clock with 20% IO delays and resetn excluded.
Keep incremental reuse on, `synth.covers=false` and
`synth.backsynth.generator=off` to isolate each seed. Coarse uses
the protected 1k profile of that time, Auto the larger partition before it; one
[rule set](../../pass/color/README.md) has replaced both.
The two profiles produce different numbers of regions for the native seed.

| Partition | Seed | Cold WNS ps | Cold TNS ps | Cold s | Edited s | Gates remapped on edit |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Coarse | balanced | −160.25 | −16,652 | 6.25 | 5.96 | 1,009 |
| Auto | balanced | −168.11 | −21,287 | 6.50 | 6.93 | 6,280 |
| Coarse | clean | −116.79 | −7,890 | 7.09 | 6.03 | 946 |
| Auto | clean | −95.78 | −11,325 | 6.20 | 6.17 | 5,737 |
| Coarse | native | −137.74 | −16,492 | 11.81 | 11.21 | 1,026 |
| Auto | native | −131.90 | −19,022 | 11.48 | 15.16 | 4,673 |

All five alternate cold mappings proved equivalent to coarse balanced.
The edit intentionally changes the circuit. For each of the six pairs,
the edited incremental result matched its own fresh edited Verilog byte
for byte. All runs timed 714 of 748 endpoints with zero loop cuts and
unresolved sinks. The timer reported complete constraints and cell models.
The larger clean mapping had the best cold WNS while smaller clean
colors had better TNS. The smaller clean edit spent 0.91 s inside USYN
and 2.85 s in backward synthesis. Cutting mapping work alone leaves the
latter cost intact.

### Use replay to choose the next budget

Each column measures the first shift edit after a cold search. The
ordinary search and the replay variants use separate workdirs. The CSV
also includes a full resume *after* replay on the already edited graph
as a separate warm observation.

| Mapping | Full search, WNS / s | Replay only, WNS / s | Resume at 20 calls, WNS / s | Replayed edits |
| --- | ---: | ---: | ---: | ---: |
| Coarse balanced | −160.25 / 5.96 | −160.25 / 4.45 | −159.66 / 5.16 | 2 |
| Coarse clean | −116.79 / 6.03 | −116.79 / 4.41 | −111.49 / 5.07 | 2 |
| Auto clean | −116.79 / 6.17 | −123.91 / 4.85 | −123.91 / 5.21 | 0 |

Both smaller mappings reproduced full-search Verilog using replay alone.
All three limited resumes proved equivalent to their respective fresh
edited results. The 20-call limit is an experimental control. The
[adaptive replay study](adaptive_asap7.md) follows up on PicoRV32 and
Rocket. It preserves the full budget if the critical path changes, an
edit disappears, timing coverage changes or worst slack deteriorates.

### Common conditions

Optimized macOS arm64, unplaced native STA, ASAP7 nine-input library
SHA-256 prefix `044efdec00038447`, 7 nm wire model, default IO loads,
virtual buffers, 5% band, no area limit, 80 calls, four rounds and
4,000,000 work credits unless stated. The screen and PicoRV32 used
control binary `5cfa7ee3887eed65`. The paired repairs used
`339d6e7fe1245293`. Arithmetic runs used two jobs and disabled incremental
reuse unless testing replay. CSV times come from the invocation and phase
reports. Single observations overlapped other jobs, so small runtime
differences are inconclusive. Area is from final STA. The separate
BSYN area includes projected buffers and excludes macros. None of these
measurements establishes a placed timing improvement.
