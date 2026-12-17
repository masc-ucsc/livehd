# Direct mapping experiments

## December 2026 frequency sweep

The three processor experiments use the ASAP7 RVT FF Liberty file from
lhdsuite, the suite's SDC for each core with only `clk_period` changed, and
fresh workdirs. They use BSYN with `synth.covers=false`,
`synth.backsynth.rounds=0`, `synth.fanout.audit=true` and otherwise the
normal memory and wire settings. This isolates local generation. The
generic arm uses `synth.ware.direct=false`. The generated arm uses `auto`.
These are synthesis-only estimates with no LEF or extracted RC. Time is
the reported synthesis invocation wall time on a shared Linux host with
concurrent runs. It is a single observation per arm.

| Core | Period ps | MHz | Generic WNS ps | Auto WNS ps | Generic area µm² | Auto area µm² | Generic s | Auto s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 | 580 | 1,724.1 | +2.18 | +5.40 | 1,804.58 | 1,759.54 | 8.0 | 7.9 |
| PicoRV32 | 400 | 2,500.0 | -2.60 | -1.72 | 2,014.97 | 1,965.65 | 8.9 | 8.4 |
| Minion | 2,350 | 425.5 | +29.27 | +30.05 | 97,122.98 | 99,002.37 | 114.9 | 114.6 |
| Minion | 2,100 | 476.2 | -7.49 | -9.21 | 97,158.01 | 99,038.06 | 148.6 | 155.9 |
| BOOM4 | 1,600 | 625.0 | -330.75 | +88.09 | 69,826.56 | 73,880.91 | 471.3 | 264.8 |
| BOOM4 | 1,400 | 714.3 | -535.00 | -57.92 | 69,898.27 | 73,843.30 | 471.2 | 274.0 |

A positive WNS means the timed setup paths met the clock. All six
generated runs had complete constraints. Only PicoRV32 had complete cell
timing. Native latches and retained initial state appear in the larger
runs, so BOOM4 and Minion are provisional. The generator reported one
load per used non-clock input bit at emission for all six PicoRV32
definitions, 54 Minion definitions and 194 BOOM4 definitions. This is
distinct from the assembled design's fanout audit. BOOM4 had one crossing
logic net with 18 loads against a limit of 16. Both generic BOOM4 runs had three nets over the limit, with 18 excess loads in total.

At 1,800 ps BOOM4 improved from −133.73 ps to +171.41 ps while area
grew 5.9%. The generic run took 500 s and the generated run 244 s. The
critical multiplier used grouped final carries. Minion was about 1.9%
larger with local generation. Neither core has a full equivalence verdict.

PicoRV32 passed full LEC at both tabulated periods and at 410, 420 and
450 ps. The extra periods produced WNS of −85.16, −103.11 and −79.43 ps,
respectively. Resynthesis at each period changed the critical path, so
these individual measurements do not establish a monotonic Fmax curve.
In particular, generic BSYN passed at 410 ps with +1.55 ps while the
generated arm missed. With normal cover search and backward rounds
enabled, PicoRV32 kept a memory-only generated plan at 580 ps (+2.18 ps)
and a generic cover at 400 ps (+6.95 ps) and 350 ps (−6.70 ps). All
three resulting netlists passed full LEC.

Full-core LEC ran for up to 300 seconds per design and period. The large
cores reached hierarchical state matching with unmatched memory state.
An unfinished proof establishes neither equivalence nor a counterexample.

### Small circuits

With `compare.py`, the ASAP7 library above, zero IO delays and a 1 ps
clock, full unsigned additions at 4, 8, 16, 32 and 64 bits passed unbounded
LEC for smallest, auto and fastest. At 32 bits the fastest generated
circuit had a 194.35 ps period versus 179.33 ps generic. At 64 bits it
reached 210.08 ps versus 225.50 ps generic. The fast circuits used more
area than generic in both cases. Four- and eight-bit products passed
full LEC at a 400 ps clock with both automatic and fastest selection.
The eight-bit generated product used 28.21 µm² versus 59.63 µm² generic
and measured 331.58 ps versus 300.36 ps generic.

The 32-bit automatic selection sweep gave the following results. Each
point passed full LEC. The local deadline was 40% of the SDC period.

| Clock ps | Selected circuit | Area µm² | Measured period ps |
| ---: | --- | ---: | ---: |
| 100 | Kogge–Stone | 37.864 | 194.35 |
| 300 | Kogge–Stone | 37.835 | 199.43 |
| 500 | Kogge–Stone | 37.835 | 199.43 |
| 700 | Brent–Kung | 23.138 | 240.40 |
| 1,000 | Grouped carry, 8 bits | 17.744 | 363.69 |
| 1,600 | Grouped carry, 8 bits | 17.744 | 363.69 |
| 3,000 | Ripple | 9.331 | 919.04 |

```sh
python3 synth/ware/compare.py "$ASAP" --blocks add --widths 32 --recipes auto --period 700 --prove
```

Standalone ASAP7 register files passed full LEC at 8×4, 8×8, 16×32,
24×32, 32×64 and 64×64. These had two reads and one write. The 64×64
design registered one read. A second 32×64 design had three reads and
two writes.

The four Sky130 cases of `memory_smoke` passed full LEC on the repository
fixture and ASAP7. They exercise old and program ordering, byte writes and
reset restoration. Its four reset cases passed on both lhdfake2n and ASAP7,
including active-low asynchronous clear and mixed per-row reset values.

### Placement

On the two-bank Sky130 fixture, five pairs of seeded and unseeded placements
used the same 80-iteration budget, resizing enabled and `synth.place.gp_seed`
values 21, 63, 1000, 2001 and 4001. Seeding lowered overflow for all five
pairs, with means of 0.7761 unseeded and 0.7514 seeded. Mean WNS changed
from −0.5452 ns to −0.5446 ns and mean HPWL rose from 6,438 to 6,498 µm.
All ten runs legalized and passed LEC. None reached the global-placement
convergence criterion. After an edit to one output expression, the next
run read six measured bank port locations from the workdir. The record carries arrival and required
times where available. This is feedback across invocations. The current
placer does not rebuild a bank inside a placement iteration.

### Cross-library check with the default setting

The 32-bit unsigned sum and 8×16 two-read, one-write bank come from
[compare.py](compare.py). PicoRV32 uses the suite's Verilog and SDC.
BSYN used the full GT2N SVT TT 0.7 V 25 °C and SKY130 HD TT 1.8 V
25 °C libraries with the corresponding technology and cell LEFs and
setRC.tcl files. The adder and bank used zero I/O delays. The clock
periods below are in ps. The two arms differ only in `synth.ware.direct`.
The first sets it to false, the second leaves it unset. The default
search times whole covers and can keep the generic incumbent.

| Platform | Circuit | Period | Cell area µm², off → default | Setup MHz, off → default |
|---|---|---:|---:|---:|
| GT2N | Sum | 180 | 9.27 → 9.27 | 7,849 → 7,849 |
| GT2N | RF | 180 | 46.09 → 38.14 | 6,614 → 8,387 |
| GT2N | PicoRV32 | 350 | 719.51 → 674.78 | 2,279 → 2,279 |
| SKY130 HD | Sum | 5,000 | 1,332.53 → 1,332.53 | 431.3 → 431.3 |
| SKY130 HD | RF | 5,000 | 6,713.94 → 6,713.94 | 762.1 → 762.1 |
| SKY130 HD | PicoRV32 | 14,000 | 110,793.76 → 110,793.76 | 93.56 → 93.56 |

These are pre-placement STA estimates. Timing cell and constraint
coverage were complete. Both standalone default results passed full LEC
on each library. PicoRV32 was checked for timing and area only in this
comparison. In a separate local-only check with covers off and zero
backward rounds, both generated sums and both generated banks also
passed full LEC. GT2N used separate gates for sum and carry and a
one-hot bank. SKY130 HD used paired adder cells and a clock-gated
binary bank. A generation diagnostic during search means that a
candidate was evaluated. It does not establish that it won.

### Signed and truncated multiplication

Full RTL equivalence passed for 54 BSYN products. The operand widths
and output width were (2,2,4), (3,5,8), (4,4,4), (3,6,5), (6,4,10),
(5,5,6), (4,4,8), (5,3,11) and (6,5,2). Each triple ran unsigned and
signed with a paired ripple adder, a paired Brent-Kung prefix adder
and a single-output gate implementation. The 5×3 signed case checks
that an 8-bit result extends correctly at an 11-bit output.
[product_smoke.py](product_smoke.py) includes this case and checks
that the low result omits unused high partial products.

The unsigned experiments below use the libraries, units and circuit
generator of the cross-library check. The 8×8 cases use default cover
selection. The 5×5 cases disable covers and backward rounds to force
the comparison with a local choice. All automatic results passed full
LEC and had complete timing coverage.

| Platform | Product | Period ps | Cell area µm², off → auto | Setup MHz, off → auto |
|---|---|---:|---:|---:|
| GT2N | 8×8 | 180 | 8.37 → 8.37 | 4,471 → 4,471 |
| GT2N | 8×8 | 230 | 8.50 → 8.50 | 4,677 → 4,677 |
| SKY130 HD | 8×8 | 5,000 | 2,532.43 → 1,868.04 | 337.91 → 271.90 |
| SKY130 HD | 8×8 | 3,000 | 2,558.70 → 2,558.70 | 335.90 → 335.90 |
| GT2N | 5×5 | 230 | 3.60 → 3.79 | 5,855 → 5,498 |
| SKY130 HD | 5×5 | 3,000 | 805.77 → 691.91 | 402.27 → 345.21 |

On SKY130 HD the smaller 8×8 result meets the relaxed clock. The
3 ns target needs the faster cover. On GT2N both 8×8 results miss
180 ps and both meet 230 ps. The separate gate implementation on GT2N
loses both area and frequency in the local 5×5 comparison.

### Remaining acceptance work

The results do not establish a universal timing, area or runtime win.
The storage search still lacks integrated enable-flop and multi-bit
flop candidates. Clock-gate admission checks the characterized setup
and hold constraints locally. That estimate needs independent placed
clock validation. The current wire estimate uses master dimensions and
cell slots. Exact pin geometry, joint sizing and routed tree costs remain
outside the local model. Further work includes detailed routing and extracted timing across
ASAP7, SKY130 and GT2N on the same large designs.

## Earlier experiments

The best first use was a register file with two asynchronous reads.
On SKY130 HD the generated 8 × 4 bank met a 1 ns target that generic BSYN
missed. The HA/FA ripple chain is the smallest adder and the slowest on both
libraries. Lookahead between the paired cells recovers most of the period, and
no single recipe wins everywhere, so `synth.ware.direct=auto` picks per block.

## Reproduction

Run [compare.py](compare.py) from the repository root with an optimized
`lhd`. The files are ordinary Liberty inputs supplied at invocation time.
The regression fixtures need neither external benchmark data nor a PDK.

```sh
python3 synth/ware/compare.py "$SKY" --node 130 --recipes ripple carry4 carry1 --prove
python3 synth/ware/compare.py "$ASAP" --node 7 --recipes ripple carry4 carry1 --prove
python3 synth/ware/compare.py "$SKY" --node 130 --mapper usyn --recipes ripple carry4 carry1 --prove
```

Measured on macOS arm64. SKY130 HD TT 25°C 1.80 V Liberty prefix `ec0e1067a35c`,
ASAP7 RVT TT merged NLDM prefix `01c72c559a01`. Each arm uses a fresh workdir,
the same fast STA setup, automatic wire RC and IO load, 1 ns clock, zero input
and output delays, native mapping and sizing. Covers are off and BSYN runs zero
backward rounds. These are single observations. Every direct run at 4 and 8 bits
passed full unbounded equivalence to the original RTL, with both mappers. The 16
and 32 bit arithmetic runs were not proven. Each timer had complete constraints
and cell timing.

Each entry is **period ps / cell area µm²** with BSYN. RF means eight words, two
asynchronous read ports and one synchronous whole-word write. Width counts bits
per operand or per word. No placement or routing enters this table. An adder of
N bits or less has no second group under `carryN` and equals `ripple`.

| Library | Block | Bits | generic | ripple | carry4 | carry1 |
|---|---|---:|---:|---:|---:|---:|
| SKY130 | add | 4 | 992 / 141 | 1796 / 73 | 1796 / 73 | 1150 / 109 |
| SKY130 | add | 8 | 1385 / 409 | 3366 / 153 | 2398 / 201 | 1531 / 288 |
| SKY130 | add | 16 | 1797 / 822 | 6506 / 313 | 2649 / 492 | 1579 / 724 |
| SKY130 | add | 32 | 2244 / 1712 | 12786 / 633 | 2890 / 1137 | 1961 / 1742 |
| SKY130 | mul | 4 | 1831 / 502 | 2951 / 310 | 2554 / 359 | 2237 / 390 |
| SKY130 | mul | 8 | 2877 / 2459 | 6091 / 1461 | 4540 / 1647 | 3624 / 1770 |
| SKY130 | mul | 16 | 4152 / 9219 | 12361 / 6291 | 5794 / 6769 | 4817 / 7201 |
| SKY130 | mul | 32 | 6964 / 35029 | 25027 / 26030 | 6958 / 27172 | 6031 / 28360 |
| ASAP7 | add | 4 | 163 / 1.72 | 189 / 1.11 | 189 / 1.11 | 162 / 1.63 |
| ASAP7 | add | 8 | 187 / 3.94 | 348 / 2.27 | 270 / 3.00 | 208 / 4.21 |
| ASAP7 | add | 16 | 209 / 9.42 | 666 / 4.62 | 322 / 7.28 | 222 / 10.69 |
| ASAP7 | add | 32 | 260 / 18.88 | 1302 / 9.30 | 341 / 16.96 | 288 / 23.81 |
| ASAP7 | mul | 4 | 221 / 6.47 | 325 / 4.64 | 320 / 5.37 | 293 / 5.76 |
| ASAP7 | mul | 8 | 400 / 33.46 | 641 / 21.43 | 523 / 24.31 | 447 / 26.22 |
| ASAP7 | mul | 16 | 583 / 121.3 | 1266 / 92.0 | 695 / 98.7 | 603 / 105.5 |
| ASAP7 | mul | 32 | 854 / 523.8 | 2536 / 378.1 | 806 / 394.6 | 729 / 412.8 |

The register file has one recipe.

| Library | Bits | generic | direct |
|---|---:|---:|---:|
| SKY130 | 4 | 1061 / 1593 | 922 / 1595 |
| SKY130 | 8 | 1061 / 3115 | 971 / 3054 |
| SKY130 | 32 | 1065 / 12020 | 1039 / 12462 |
| ASAP7 | 4 | 177 / 22.8 | 140 / 26.2 |
| ASAP7 | 8 | 160 / 44.5 | 141 / 50.7 |
| ASAP7 | 32 | 177 / 168.2 | 180 / 197.5 |

Groups of two (`carry2`) fell between `carry4` and `carry1` and groups of eight
were rarely better than either, so the automatic search uses neither.

## Whole-design selection

The design has a critical 16 × 16 product feeding a 32-bit sum, a second product,
a 32-bit and a 16-bit adder, and an 8 × 16 register file with two reads. Both
arms use BSYN defaults with covers on. Area is in µm². `cells` is the reported
cell area. `total` adds the estimated fanout buffers, which the search also
counts: a generated register file contains some of its own buffers.

| Library | Clock ps | cells, false → auto | total, false → auto | Period ps, false → auto |
|---|---:|---:|---:|---:|
| SKY130 | 5000 | 33153 → 31468 | 35142 → 33392 | 5096 → 5074 |
| SKY130 | 8000 | 31680 → 29154 | 34143 → 30435 | 5917 → 6809 |
| SKY130 | 20000 | 30254 → 26387 | 32636 → 27668 | 6251 → 13326 |
| ASAP7 | 600 | 452.0 → 452.0 | 491.4 → 491.4 | 907 → 907 |
| ASAP7 | 1000 | 443.2 → 419.5 | 482.6 → 454.8 | 948 → 997 |
| ASAP7 | 1500 | 439.9 → 379.3 | 479.3 → 414.6 | 962 → 1500 |
| ASAP7 | 2500 | 428.4 → 378.6 | 465.7 → 413.9 | 1000 → 1524 |

No generated plan won at 600 ps on ASAP7. A failing design pays for the extra
rounds: at 750 ps the run went from 28 to 43 s. The same RTL with 6-bit operands
passed full equivalence at two clocks per library. The 16-bit version passed
sampled equivalence only.

On picorv32 only one 32-bit adder and the register file are eligible. With a
relaxed clock, SKY130 total area went from 107314 to 106730 while cell area rose
from 90307 to 95325, because the generated register file replaces estimated
buffers with cells. ASAP7 kept the generic design.

## Wire length before placement

[wire_fit.py](wire_fit.py) places each block between registers, twice, and
compares the tree length of every net inside a block with two estimates. The
default packs the endpoints of a net together. `synth.wire_spread=true` grows the
region with the fanout, up to the area of all cells, with no fitted constant.
Entries are total estimated length over total placed length.

| Fanout | SKY130 packed | SKY130 spread | ASAP7 packed | ASAP7 spread |
|---|---:|---:|---:|---:|
| 1 | 0.63 | 0.63 | 0.62 | 0.62 |
| 2 to 3 | 0.44 | 0.75 | 0.51 | 0.88 |
| 8 to 15 | 0.24 | 0.67 | 0.20 | 0.56 |
| 16 to 31 | 0.16 | 0.66 | 0.14 | 0.57 |
| 32 and more | 0.14 | 0.96 | 0.09 | 0.62 |
| all | 0.33 | 0.75 | 0.30 | 0.63 |

Ordinary mapped logic shows the same bias. Estimates built from the generated
rows and columns did not beat this model. Two placements of one netlist already
differ by about half a natural log unit on single-sink nets, which bounds what
any estimate before placement can do there.

On generic picorv32 with SKY130, a 4 ns clock and 50% utilization, the unplaced
period was 3590 ps packed and 3746 ps spread. The placed periods were 4061 and
3934 ps. One design and one library do not settle the default.

## Relative placement

On the small repository SKY130 Liberty and LEFs, the direct 8 × 4
one-read bank used a binary read tree. With two instances of one bank
definition, the placer received two independent groups. Both placed
netlists passed LEC in the repeated-bank regression. Separate exploratory
runs used 80 global iterations, density grid 8 and legalization, with
identical settings for free and seeded starts. The two-bank measurement
swapped read and write addresses on the second instance and added an XOR
on its output. The regression also exercises a separate third address.

| Design | HPWL µm, free → seeded | Estimated MHz, free → seeded |
|---|---:|---:|
| One bank | 3107 → 3293 | 949 → 930 |
| Two banks | 5999 → 6008 | 648 → 653 |

All four placements were legal. Global placement had not converged at
this iteration budget and these runs did not route. The data give no
reliable advantage to either pose. Keep `synth.ware.seed=false` as a control
and evaluate a wider range of bank shapes and placement budgets before
changing general placement policy.

## Local RC calibration on PicoRV32

The training run used the ASAP7 RVT FF corner at 580 ps with the
[ORFS ASAP7](https://github.com/The-OpenROAD-Project/OpenROAD-flow-scripts/tree/master/flow/platforms/asap7)
technology and cell LEFs and setRC.tcl, 30% utilization, 300 initial
iterations and the global router checkpoint. The
[calibration script](../bsyn/fit_ware.py) fit the same local roles
for all technologies. It wrote only dimensionless length multipliers.

The comparison runs used 24% utilization, 35% density, timing-driven
placement and legroute feedback disabled, legalization and a global
routing SPEF. ASAP7 used 650 iterations and a one-hot memory. The
repository SKY130 HD fixture used 350 iterations, a 4 ns period and a
binary memory. All runs used BSYN, direct auto, covers off and zero
backward rounds. These are different placements of the same core.
The reference is the global routing grid, with no detailed routing
or signoff extraction. Each comparison used byte-identical routed SPEFs
with and without the partial fit. Only nets matched by their driver and
all sinks are included.

| Library and nets | Matches | C MAE fF, base → fit | Max path R MAE Ω, base → fit |
|---|---:|---:|---:|
| ASAP7, memory | 3,767 | 0.760 → 0.690 | 123.82 → 119.82 |
| ASAP7, all generated | 5,910 | 0.589 → 0.528 | 100.01 → 95.97 |
| SKY130, memory (all generated) | 9,987 | 0.787 → 0.725 | 16.54 → 16.34 |

A capacitance-only fit raised SKY130 resistance MAE to 18.75 Ω. That
observation motivated the joint correction, so SKY130 is a development
comparison. The joint fit still increased SKY130 p90 absolute errors
from 1.243 to 1.256 fF and 23.15 to 23.32 Ω. The 10 multi-sink read
nets account for much of the SKY130 mean improvement. Check local
errors before reusing factors across different memory architectures.

## Temporary RF macros during macro planning

Compare `synth.place.macro.ware_as_macro=` and `memory`. The first arm
retains individual cells. The second uses a zero-halo macro for each
generated register file during macro GP, alignment and legalization. At the end of the stage,
every movable cell gets its own coordinate and the original connectivity
returns. In both arms only SRAM instances remain fixed. See the
[placement options](README.md) and [map generator](memory_map.py).

For each core the two December 2026 runs use independent copies of
the same mapped checkpoint at `fp_plan.boundary_resynth`. Both used
the ASAP7 setup above, with a 1,600 ps target on BOOM4 and 2,350 ps on
Minion. The runs stopped at `--until global_router`. These measure
placement and global routability before terminal legalization. Timing
feedback was disabled and the clock targets are not timing verdicts.

| Setting under `synth.` | Value |
|---|---|
| `mapper`, `ware.direct`, `covers`, `backsynth.rounds` | bsyn, auto, false, 0 |
| `drop_init`, `clock.gate`, `place`, `place.legalize`, `route` | true, false, true, true, true |
| `memory` | auto on BOOM4, sram on Minion |
| `place.policy.fast`, `place.macro.arrangement_search` | true, false |
| `place.utilization`, `place.density` | 0.26, 0.40 |
| `place.io_iterations`, `place.iterations`, `place.fp.iterations`, `place.final.iterations` | 60, 250, 250, 1000 |
| `place.cell_repulsion.weight`, `place.macro.timing_interval`, `place.timing_driven` | 0, 0, false |
| `place.legroute.plan.rounds`, `place.legroute.plan.tile_rounds` | 1, 1 |
| `place.legroute.plan.iterations`, `place.legroute.plan.timing_interval` | 100, 100 |

Minion with `memory=auto` produced no SRAM macro. A control pair through
`final_plan.virtual_buffers` produced byte-identical DEF files for
807,847 components. With the standard `sram` threshold, four definitions
produced 18 hard instances. Another 48 generated banks comprising 43,427
cells could participate in macro grouping. BOOM4 had six hard instances,
183 generated banks and 191,068 generated memory cells. The macro solver
could omit 41,811 and 189,674 internal nets respectively.

### Placement and route results

Each row compares independent RF cells with temporary RF macros, in that
order. Both runs include the macro and final cell stages. The longer
runs used 1,500 macro iterations with the same 1,000 final iterations.
The smaller BOOM4 die uses a separate build restored from the mapper.
Two grouped BOOM4 runs (40% density target) resumed at the global
router checkpoint after an interruption while writing reports.
Compare the two arms within each row first. Changing the density target
alone leaves die area unchanged.

| Core | Macro steps | Util / target % | Die mm² | Macro estimate MHz | Cell estimate MHz | GR verdict | GR checkpoint MHz | Post-GR HPWL m |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| BOOM4 | 250 | 26 / 40 | 1.2114 | — | 51.43 → 56.23 | passed | 51.37 → 56.17 | 15.08 → 15.83 |
| BOOM4 | 1500 | 26 / 40 | 1.2114 | 92.84 → 99.10 | 91.69 → 88.33 | passed | 91.59 → 88.31 | 12.56 → 12.46 |
| BOOM4 | 1500 | 26 / 30 | 1.2114 | 86.69 → 88.91 | 94.26 → 93.15 | passed | 94.68 → 93.12 | 13.33 → 13.28 |
| BOOM4 | 1500 | 36 / 40 | 0.8755 | 101.50 → 121.49 | 111.76 → 131.84 | passed | 111.74 → 132.60 | 11.27 → 11.08 |
| Minion | 250 | 26 / 40 | 0.4393 | — | 28.61 → 53.85 | passed | 28.62 → 53.87 | 11.02 → 9.30 |
| Minion | 1500 | 26 / 40 | 0.4393 | 6.81 → 28.38 | 29.73 → 47.31 | passed | 30.13 → 47.44 | 9.70 → 9.87 |

A passing real-capacity global route has zero unrouted nets and zero
track overflow. The conservative feedback pass reserves capacity and
can still show unresolved nets. Frequencies use the single-clock period
minus setup WNS, holding I/O delays fixed. GR checkpoint timing uses
placement parasitics before terminal legalization. No detailed-route
timing or timing closure is implied. The macro estimates are independent
macro-only reruns whose RC identities differ from the routed runs.
The estimates after cell placement ranked all four 1,500-step pairs
correctly. The macro estimates reversed the ordering of both 26%
utilization BOOM4 pairs.

The 0.8755 mm² BOOM4 die with temporary RF macros was the best tested
point by both area and GR checkpoint frequency. Grouping improved the
estimate 18.7% at that size and cut the summed HPWL of the 189,674
internal bank nets from 455.75 to 427.82 mm. The larger BOOM4 die
favored floating cells at both density targets. All six BOOM4 SRAMs
retained their positions and orientations in each comparison. On the
smaller die all 46 proposed alignment groups snapped exactly. At
26% utilization and 40% target, 45 of 46 did.

On BOOM4, 168 of 183 temporary banks touched another macro at 250
iterations. At 1,500 iterations, 19 touched at a 40% target and none
at 30% on the same die. The fraction of ordinary cell area intersecting
the RF rectangles dropped from 75.58% to 0.36% and 0.05%, respectively.
Only macros require legalization at this stage. At the handoff the
banks occupy disjoint rectangles and carry no halo. Their cells can
separate during final placement. The hard SRAMs retain their poses.

## Dense global routing

PicoRV32 uses BSYN at 580 ps, the ASAP7 inputs above and a policy LEF
with the same staggered tracks, pin limits, 25 µm tap spacing and 25%
routing reserve as the previous built-in settings. We disabled covers,
clock gating, timing-driven GP and backsynthesis rounds. Placement used
the fast policy, 500 iterations, 60 I/O iterations and a density target
following utilization. We allowed eight feedback rounds of 100 iterations
each with a timing refresh every 100 iterations. Each point started in
its own workdir with area restarts disabled and stopped at the global
router. The two columns in each pair show the default and then
`synth.place.legroute.plan.dense=true`.

| Utilization | Die µm² | Measurements | Wall seconds | Estimated MHz |
|---:|---:|---:|---:|---:|
| 40% | 4684.7 | 5 → 1 | 48.0 → 33.6 | 1330.5 → 1297.9 |
| 55% | 3445.4 | 5 → 1 | 47.4 → 33.9 | 1466.5 → 1448.0 |
| 70% | 2729.5 | 5 → 2 | 46.2 → 36.7 | 1567.4 → 1556.8 |
| 80% | 2404.1 | 5 → 1 | 47.6 → 34.6 | 1432.6 → 1406.2 |

All eight full-capacity checks passed with zero overflow and every net
connected. None met the 580 ps timing target. Wall times include synthesis
and placement with concurrent runs on a shared host during regression.
Frequencies use placement RC at the GR checkpoint. With synthesis at
`6708dac94`, dense mode saved 21–30% of elapsed time and gave up 0.7–2.5%
of estimated frequency. At 80% the die was 12% smaller than at 70%.

With `synth.place.legroute.real_share=0.26`, both 40% runs passed.
At 80% a cut across the placed nets required more tracks than available.
Dense mode stopped after three measurements when this deficit stalled.
The final route still failed with 682 tracks of overflow (default 786).
At 70% there was no such bound. Dense mode reduced overflow from 821 to
703 tracks but exhausted all nine measurements, taking 58.4 s against
46.9 s. A decreasing overflow count alone cannot predict success.

For automatic search we restored the normal restart budget and set
`synth.place.utilization=0`. At standard capacity the first 80% trial
passed in 24.3 s. At 26% track capacity, 80% and 60% failed, 50%, 55%
and 57.5% passed, then 58.75% missed by four tracks. A final placement
confirmed 57.5% and saved it. This took 283 s for seven placements.
A second invocation in that workdir confirmed 57.5%, rejected 62.5%
and 60%, then passed at 58.75% in 138 s total. The placement changed
on replay. A previous result gives a starting point, and a failed
route at one placement does not prove the die impossible. Host load
also changed between runs, so compare the attempt counts first.
