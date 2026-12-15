# Choosing multiplier and adder implementations on ASAP7

On these four lhdtrack designs, automatic native USYN beat ABC on both
the wire estimate and independent ideal-wire timing. BSYN generated the
same arithmetic alternatives. Its per-endpoint setup guard often kept the
old mapping even when both worst and total negative slack improved.

## How to repeat

Use the lhdtrack `syn_lhdcmp_{abc,usyn,bsyn}_{phys,ideal}` flows for the
four widths below. The **BSYN 5%** column now matches the default. Use
`--set synth.backsynth.critical_band_percent=0` to reproduce the **BSYN**
column with the band disabled. Leave `synth.covers`,
`synth.multiplier` and `synth.adder` automatic. The band is a percentage
of the endpoint's setup budget. It allows an already failing endpoint
outside the protected band to lose slack when WNS and TNS both improve.
A passing endpoint must still pass.

* LiveHD control at `71450aec3` (same code as `15b7fea7d`), lhdtrack
  `7aeff908d`, optimized macOS arm64 builds, incremental reuse off.
  The [measurements](datapath_asap7.csv) include run IDs and netlist digests.
  Binary SHA-256 prefixes are `de4cb8fd05122fb7` for control,
  `a1b2bda3192b281e` for the intermediate Dadda-only experiment and
  `0e1e6b357fc2d166` for both final runs. The intermediate build also
  used an earlier compressor input ordering. Compare the whole change.
* The same ASAP7 RVT TT merged Liberty (SHA-256 prefix
  `01c72c559a01128d`), per-design SDC and 400 ps virtual clock apply to
  every mapper. These are combinational designs with zero port delays.
  All reported periods exceed the target.
* `phys` uses LiveHD fast STA with automatic wire RC and IO load at
  7 nm. `ideal` maps with both set to zero and scores the emitted netlist
  with OpenSTA. The CSV slack columns always come from LiveHD. These
  runs have no placement or routing. Area is the tracker cell area of
  the emitted design, excluding estimated virtual trees.
* BSYN used the direct balanced seed, upstream search, four rounds,
  80 calls, 4,000,000 work units and no area ceiling. USYN used native
  mapping. The control ABC flow is unchanged. Elapsed seconds cover
  synthesis, with up to six concurrent tracker jobs and some overlapping
  compilation. Single observations show cost scale only.

## Results

The baseline columns use the control build. The final USYN and BSYN
columns use automatic covers. At measurement time only the final column enabled the 5% band.

### Wire-aware period in ps

| Design | ABC | USYN before | USYN | BSYN before | BSYN | BSYN 5% |
|---|---:|---:|---:|---:|---:|---:|
| fma/bw32 | 913.8 | 1006.7 | 674.1 | 1152.7 | 1152.7 | 741.6 |
| add_mul_sgn/bw12 | 616.4 | 609.6 | 596.3 | 661.1 | 661.1 | 607.9 |
| carry_save_compare/bw20 | 762.0 | 712.2 | 628.4 | 759.0 | 665.9 | 665.9 |
| dot_product/bw16 | 746.9 | 737.0 | 621.0 | 756.6 | 756.6 | 654.6 |

### Wire-aware area in µm² and synthesis seconds

Each entry gives area / seconds.

| Design | ABC | USYN | BSYN | BSYN 5% |
|---|---:|---:|---:|---:|
| fma/bw32 | 1614.0 / 500.7 | 586.5 / 44.7 | 494.5 / 41.8 | 481.0 / 41.8 |
| add_mul_sgn/bw12 | 156.7 / 27.6 | 86.6 / 13.3 | 88.3 / 21.2 | 79.8 / 22.8 |
| carry_save_compare/bw20 | 186.7 / 87.6 | 218.6 / 15.2 | 200.5 / 22.2 | 200.5 / 22.5 |
| dot_product/bw16 | 666.1 / 227.6 | 277.2 / 17.7 | 259.3 / 15.0 | 233.6 / 16.3 |

### Ideal-wire OpenSTA period in ps

| Design | ABC | USYN before | USYN | BSYN before | BSYN | BSYN 5% |
|---|---:|---:|---:|---:|---:|---:|
| fma/bw32 | 824.6 | 937.9 | 626.6 | 1062.8 | 659.3 | 659.3 |
| add_mul_sgn/bw12 | 573.0 | 556.1 | 544.5 | 604.0 | 604.0 | 551.0 |
| carry_save_compare/bw20 | 655.1 | 677.0 | 594.5 | 685.1 | 615.8 | 615.8 |
| dot_product/bw16 | 684.7 | 664.8 | 566.5 | 687.7 | 687.7 | 687.7 |

## What decided the result

* **FMA and dot product.** USYN selected Dadda with prefix carry for
  both. The intermediate multiplier alone reached 834.0 and 700.6 ps.
  The final implementation can pass both rows directly into a local sum
  and try the final carry architecture in the same mapping. Two products
  in one color are eligible even when the single-product CSA retry has
  no candidate.
* **Carry-save compare.** Both mappers picked Dadda alone. One output
  leaves no conflict between worst slack and the other endpoint floors.
  ABC used less cell area than either native implementation.
* **Signed pre-add.** USYN and BSYN with the band picked Dadda with
  Sklansky. Plain Dadda took bit 4 from +4.69 to −4.33 ps and failed
  the passing-output check. The pre-add alternative avoided that loss.
* **Endpoint guards.** On wire-aware FMA, plain Dadda improved the
  seed WNS from −755.72 to −341.08 ps. Bit 6 moved from −20.06 to
  −24.82 ps, enough to block the default choice. The 5% rule admitted
  that trade. It still rejected the faster prefix option when bit 5
  moved from +13.35 to −9.47 ps. Ideal-wire dot product kept the base
  because both alternatives turned bit 6 negative. The seed scores
  include BSYN's area adjustment and precede local edits and final STA.

The next experiment should measure the band after placement on a wider
sample and isolate the critical product before remapping large designs.
The 5% default still needs validation beyond these four combinational cases.
The regression suite checks small mapped examples against RTL across
all three mappers. The tracker rows are timing and area measurements
without a full-width equivalence proof.
