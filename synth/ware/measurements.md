# Direct mapping experiments

The best first use was a register file with two asynchronous reads.
On SKY130 HD the generated 8 × 4 bank met a 1 ns target that generic BSYN
missed. The direct HA/FA carry chain lost timing on both libraries. Keep
the generic arm available even when a library has both functions.

## Reproduction

Run [compare.py](compare.py) from the repository root with an optimized
`lhd`. The files are ordinary Liberty inputs supplied at invocation time.
The regression fixtures need neither external benchmark data nor a PDK.

```sh
python3 synth/ware/compare.py "$SKY" --node 130 --prove
python3 synth/ware/compare.py "$SKY" --node 130 --mapper usyn --widths 4 --prove
python3 synth/ware/compare.py "$ASAP" --node 7 --widths 4 --prove
```

Measured on macOS arm64, optimized binary SHA-256 prefix `5ca8cb3b9f0e`.
SKY130 HD TT 25°C 1.80 V Liberty prefix `ec0e1067a35c`, ASAP7 RVT TT merged
NLDM prefix `01c72c559a01`. Each arm uses a fresh workdir, the same fast
STA setup, automatic wire RC and IO load, 1 ns clock, zero input and
output delays, native mapping and sizing. Covers are off and BSYN runs
zero backward rounds. These are single observations of the complete
synthesis process, including startup, Liberty parsing and Verilog emission.
The wall times exclude LEC. Each of the twelve direct runs
passed full unbounded equivalence to the original RTL. Each reported timer
had complete constraints and cell timing.

Each pair below is **generic → direct**. Period is the reciprocal of the
reported setup frequency. RF means eight words, two asynchronous read
ports and one synchronous whole-word write. Width counts bits per operand
or per word. No placement or routing enters this table.

| Library | Mapper | Block | Bits | Period ps | Cells | Area µm² | Wall s |
|---|---|---|---:|---:|---:|---:|---:|
| SKY130 | BSYN | add | 4 | 992.14 → 1795.62 | 15 → 4 | 141.386 → 72.570 | 0.631 → 0.671 |
| SKY130 | BSYN | add | 8 | 1385.01 → 3365.71 | 35 → 8 | 409.142 → 152.646 | 0.635 → 0.674 |
| SKY130 | BSYN | mul | 4 | 1831.49 → 3045.24 | 68 → 28 | 501.731 → 310.298 | 0.966 → 0.680 |
| SKY130 | BSYN | mul | 8 | 2877.22 → 6545.20 | 324 → 120 | 2458.608 → 1461.402 | 1.041 → 0.674 |
| SKY130 | BSYN | rf | 4 | 1060.83 → 921.60 | 145 → 181 | 1592.778 → 1595.280 | 0.659 → 0.686 |
| SKY130 | BSYN | rf | 8 | 1060.83 → 970.74 | 272 → 333 | 3115.488 → 3054.179 | 0.679 → 0.691 |
| SKY130 | USYN | add | 4 | 1062.48 → 1795.62 | 15 → 4 | 158.902 → 72.570 | 0.605 → 0.624 |
| SKY130 | USYN | mul | 4 | 1711.25 → 3045.24 | 50 → 28 | 450.432 → 310.298 | 0.618 → 0.621 |
| SKY130 | USYN | rf | 4 | 1060.52 → 921.60 | 148 → 181 | 1579.014 → 1595.280 | 0.597 → 0.630 |
| ASAP7 | BSYN | add | 4 | 163.00 → 188.97 | 15 → 12 | 1.720 → 1.108 | 2.587 → 2.743 |
| ASAP7 | BSYN | mul | 4 | 221.27 → 327.21 | 62 → 52 | 6.474 → 4.622 | 3.695 → 2.732 |
| ASAP7 | BSYN | rf | 4 | 176.54 → 140.33 | 133 → 303 | 22.774 → 26.229 | 2.676 → 2.747 |

The SKY130 4-bit adder bound one HA and three FAs. The 8-bit product
reduced wall time by about 35% but more than doubled the period. On ASAP7,
alternating the polarity of the carry and complementing two inputs of
the next stage reduced the 4-bit adder from 12 to 10 cells. Period rose
from 189 to 303 ps. That variant was discarded. Next compare a grouped
carry network and a generic final adder after paired compression.

## Whole-design selection

With `synth.ware.direct=auto`, normal covers, BSYN defaults and the same
SKY130 constraints, the cover timer selected the generated 8 × 4 RF.
Its WNS went from −60.8 to +78.3 ps, area from 1592.78 to 1595.28 µm².
On add8 it rejected the generated chain at −2304.4 ps against −385.0 ps
for the baseline. These scores are at cover selection, before later edits.

Reissuing the automatic command with Verilog emission in the same workdir
gave identical netlist hashes for both designs. Wall time was 1.75 → 1.60 s
for RF and 1.67 → 1.63 s for add8. Switching direct off and on in that
workdir changed the emitted implementations. This exercises option invalidation.
Automatic cover trials still cost time. A persistent per-occurrence decision
and a local post-placement repair loop remain open.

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
