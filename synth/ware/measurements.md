# Direct mapping experiments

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
