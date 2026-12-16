# Timing-driven region selection

On PicoRV32, remapping six of 25 regions recovered almost all the worst
slack benefit of whole-design cleanup. The local search used 46% less wall
time and 52% less CPU time than the full recipe list. Its TNS deficit was
3.2% smaller, WNS was 0.305 ps worse and area was 2.05% higher. These are
single unplaced runs on a shared machine.

## PicoRV32 on ASAP7

| Cold search | Wall s | CPU s | Peak MiB | WNS ps | TNS ps | Area µm² | Full / local sizing |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Covers off | 6.322 | 6.323 | 520 | −160.252 | −16,651.58 | 1,601.95 | 1 / 0 |
| Full recipes | 16.930 | 16.879 | 566 | −124.000 | −8,846.51 | 1,525.33 | 7 / 0 |
| Automatic | 9.155 | 8.165 | 531 | −124.305 | −8,561.03 | 1,556.60 | 1 / 1 |

The first local experiment changed the operations and cleaned the remaining
regions on near-worst paths. It rejected that combination and finished at
−165.81 ps WNS. Whole-design cleanup clearly won. The second experiment
also tried cleanup across failing paths, with the original operators. It
reached −124.305 ps. The final policy tries that cleanup first when the
near-worst set mixes ordinary logic with carries or shifts and has no
product reduction to try. A win ends the logic recipe search. The three
regions in the initial 5% band led to six definitions on failing traces.
The chosen cover reused 19 cached regions on the cold run. The sizer reused
3,802 definition cells and reported 379 boundary cells and 3,276 searched
cells. The register file was an SRAM macro, so automatic selection avoided
two unproductive ware trials. No trial workers were needed.

Two unchanged runs with Verilog emission took 6.577 and 5.904 s. Both hit
25/25 mapped regions and replayed both sizing plans. All three reported
identical BSYN seed metrics (WNS −135.525 ps, TNS −11,380.805 ps). The
subsequent optimizer replayed one and then two previous edits and accepted
one additional edit each time. Final WNS was −117.504 and −112.236 ps.
The emitted netlists therefore differ. These runs measure continued search,
not a no-op manifest replay.

Measured 2026-12-15 on macOS arm64 with optimized lhd SHA-256 prefix
`6bf162dca224`, lhdsuite `1fbeee2`, picorv32_top, picorv32.v and
picorv32_top.v with `-Dassert(assert_expr)=`. Use the design SDC with only
the clock period changed to 400 ps. Use the experimental nine-input ASAP7
RVT FF Liberty `044efdec00038447`. Each cold arm had a fresh workdir.
All arms requested mapped Verilog, result JSON, stats and bench traces.
Wall time and CPU include command startup. Peak is process maximum RSS
from wait4. Timing and area come from the final unplaced STA design row,
including SRAM area. All arms used the same 7 nm RC proxy and I/O model.
No placement, routing or independent PicoRV32 proof was run.

```
synth.mapper=bsyn  pass.usyn.tmap=native  synth.backsynth.repair=false
synth.memory=sram  synth.memory.max_bits=257  synth.tech_node_nm=7
synth.fanout.audit=true  lhd.jobs=1  lhd.ram_max_mb=2048  lhd.ram_host_share=true
synth.covers=false|full|auto
```

## Sky130 operator checks

The [regression](cone_selection_smoke.py) has independent adder and
shifter outputs alongside the operation under test. The small sweep used
the same pins and 0.1 ns SDC, the repository Sky130 HD Liberty wire-load
model, one job, and zero post-cover rounds. The product is the low eight
bits of each operand multiplied together. The MAC adds the 20-bit first
operand. Values below are full → automatic, with timing in ns.

| Case | Wall s | WNS | TNS | Area µm² |
| --- | ---: | ---: | ---: | ---: |
| 20-bit add, fine | 0.285 → 0.101 | −1.071 → −1.071 | −51.79 → −51.87 | 3268 → 3156 |
| Product, fine | 1.031 → 0.344 | −2.378 → −2.378 | −59.17 → −59.17 | 3735 → 3735 |
| MAC, fine | 1.066 → 0.242 | −3.552 → −3.563 | −85.19 → −85.23 | 4538 → 4538 |
| MAC, coarse | 0.946 → 0.196 | −3.071 → −3.046 | −80.66 → −81.37 | 4446 → 4891 |
| Shift, fine | 0.416 → 0.119 | −0.922 → −0.922 | −52.19 → −52.19 | 2634 → 2634 |

On the fine MAC, Dadda plus prefix lost on TNS. The reduction-only retry
recovered most of the full search's gain. On the coarse MAC the combined
trial won on WNS, with roughly 10% more area than the full search winner.
The next step is to compare smaller alternatives at a common slack target
inside the same coarse color. A baseline can be cheaper than a wider carry
network, but it can also have substantial redundant Boolean logic. Neither
is guaranteed by its slack alone.
