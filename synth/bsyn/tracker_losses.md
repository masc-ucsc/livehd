# Why the USYN + BSYN tracker arm lost

The 20261214T075020 mascm1 report compared 183 timed configurations
of USYN + BSYN against USYN + native. BSYN won 97, tied 12 and lost 74.
The full report's geometric mean frequency ratio was 0.9774.
**This study selects just those 74 losses.** Its ratios cannot estimate
whole-suite improvement. [Per-configuration results](tracker_losses.csv)
include every loss, in order of increasing original frequency ratio.

Only 48 of 74 inputs had a single initial synthesis color. Of the other
26, 18 had two colors. Only 27 had a single nonempty mapped definition
region. The initial color count and final region count measure different
things. The tracked BSYN arm made no backward edit on 16 of the losses.

## Repeating the comparison with the same RC model

Both arms got the same 400 ps SDC, Liberty, SAT optimization, automatic
output load (9.91885 fF), native mapping provider and `synth.tech_node_nm=7`.
The final LiveHD fast timer reported identical RC parameters on all rows.
The unplaced estimate used node-scaled footprints, 43.36735 Ω/µm and
0.207184 fF/µm. Each netlist retains its own fanout and area. No placement,
routing or hard area cap. Compare final WNS on both sides, excluding
the search timer's extra area stretch. The equivalent period is 400 − WNS.

| Candidate against native USYN | Wins | Ties | Losses | Frequency ratio | Area ratio | Median wall s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Native USYN reference | | | | 1.000 | 1.000 | 3.82 |
| BSYN with tracker seed, search off | 8 | 53 | 13 | 0.9984 | 1.006 | 3.82 |
| BSYN with tracker seed, upstream | 53 | 15 | 6 | 1.1050 | 1.047 | 4.55 |
| BSYN with native seed, upstream | 55 | 19 | 0 | 1.1064 | 1.042 | 4.52 |

Four rows have incomplete timing because some flops lack a clock.
They are `br_ram_flops`, `br_cdc_fifo_ctrl_pop_1r1w`,
`br_cdc_stable_data` and `br_cdc_stable_data_autoupdate`.
On the **70 complete rows**, tracker-seed BSYN won/tied/lost 49/15/6,
and native-seed BSYN scored 52/18/0. On just the 48 single-color
inputs the corresponding counts were 32/11/5 and 33/15/0.

The [provider](../../pass/tmap/tmap_provider.cpp) disables the native
peephole rewrites for `synth.backsynth.seed=usyn`. The tracker explicitly
requests this variant. `seed=native` preserves the normal USYN cover and
is already the default for `synth.mapper=bsyn` in LiveHD. On every row,
the native seed matched ordinary USYN's area and WNS within 0.01 µm² and
0.001 ps, and the tracker seed matched its own search-off control.
Upstream search beat its tracker seed 57 times and tied 17 times.

### The six remaining losses with the tracker seed

Periods in ps, lower is better. Every loss started before backward search.

| Design | Native | Tracker seed | After search | Native seed + search |
| --- | ---: | ---: | ---: | ---: |
| br_delay_shift_reg | 189.16 | 204.64 | 204.64 | 189.16 |
| br_arb_lru | 374.99 | 398.84 | 395.90 | 374.19 |
| br_counter_decr | 377.89 | 395.13 | 380.69 | 368.21 |
| br_amba_axil_msi | 356.52 | 359.93 | 359.43 | 355.92 |
| br_demux_addr_decode | 396.75 | 397.74 | 397.74 | 396.75 |
| br_fifo_flops | 394.19 | 395.00 | 394.26 | 394.19 |

* On `br_delay_shift_reg` the same shift-enable path ends in AO22 → AOI22
  with native peepholes and AO22 → AND2 → AOI21 without them. The latter
  cover has 281 cells versus 214. No backward edit won.
* On `br_arb_lru` the native cover has 983 cells versus 994. Search
  recovered 2.94 ps of a 23.85 ps deficit and moved the critical capture
  from state bit 120 to 121. Starting from native retained the faster cover.

## Why the published comparison looked different

1. **Different synthesis constraints.** In the saved recipes only BSYN
   got `synth.sdc`. Both arms specified `synth.delay=400`. All 74 BSYN
   runs did design sizing, and five compared multiple covers. The original
   native controls did neither. With the SDC supplied to native too,
   native lost frequency against its original result on 59 of 74 unloaded
   OpenSTA checks. Holding the original BSYN netlists fixed, the loss
   count against these matched controls dropped from 74 to 28.
2. **Different loads between optimization and scoring.** Both original
   OpenSTA arms had no wire parasitics and no external output load. LiveHD
   used 9.91885 fF during synthesis. Repricing the original netlists in
   OpenSTA with that load on both sides flipped 38 losses into wins.
   These effects overlap. The counts should not be added.
3. **Different initial covers.** Compare native and tracker seeds separately
   at the same load. Changing only the seed closes the six losses above.
   Keeping the same load through the entire flow also matters with the
   native seed.

For example, `br_demux_bin` had a published period of 26.76 ps for native
and 61.41 ps for BSYN. Supplying the SDC to native gave 39.87 ps. At the
synthesis load, OpenSTA measured 231.88 ps for that native netlist and
228.22 ps for BSYN. Optimizing both at zero external load instead gave
39.87 and 36.22 ps on unloaded OpenSTA. The choice of load changes which
edit the search should make.

### Independent OpenSTA checks

Each row uses identical output loading and no wire parasitics for both
OpenSTA arms. The 7 nm RC table above uses LiveHD's timer throughout.

| Synthesis load | OpenSTA load | BSYN seed | Wins / ties / losses | Frequency ratio |
| --- | --- | --- | ---: | ---: |
| Auto | 0 | usyn | 24 / 22 / 28 | 0.9674 |
| Auto | Auto | usyn | 53 / 16 / 5 | 1.1003 |
| Auto | Auto | native | 52 / 20 / 2 | 1.1040 |
| 0 | 0 | usyn | 57 / 12 / 5 | 1.0642 |
| 0 | 0 | native | 60 / 13 / 1 | 1.0706 |

The last loss is `br_cdc_fifo_ctrl_pop_1r1w` (123.47 → 128.76 ps).
The SDC excludes push reset. OpenSTA reports pop reset to read-address
valid, while LiveHD flags 185 untimed flops. Audit clock and reset
coverage before treating this as a search regression. At the automatic
load, the other independent loss is `br_fifo_flops` (383.0555 → 383.1245 ps).
The full suite still needs a matched rerun including the original wins.

## Reproduction and data

Used the tracker-staged optimized LiveHD binary `46c2d804fd750c3a`, ASAP7
RVT TT (tracker library ID `f1474fb23977fd54`) and OpenSTA 3.1.0. Checked
all 1,761 unique recorded source digests. Used the logged Slang filelists,
defines, parameters and `pass.satopt=true` with incremental reuse disabled.
Reused the saved normalization and STA scripts in scratch directories.
The original 148 OpenSTA periods reproduced within 0.001 ps. No changes
to the tracker, ledger or defaults. These timing comparisons do not
establish RTL equivalence.

The CSV names the saved arms `orig` (native) and `tracked` (BSYN).
All other arms got the SDC. `native` is ordinary USYN, `seed` uses
`seed=usyn search=off`, `bsyn` uses `seed=usyn search=upstream`, and
`keep` uses `seed=native search=upstream`. All mapped through native TMAP.
Plain periods are unloaded OpenSTA. `load` sets 9.91885 fF in OpenSTA,
`zero` sets `synth.io_load=0` and scores unloaded, and `rc` selects
the matched LiveHD RC experiment. Area, edits and synthesis wall seconds
refer to the RC runs. Wall times include emission with overlapping jobs.
Frequency is the geometric mean of reference period divided by candidate
period. Area is candidate divided by reference. Frequency ties use a
relative tolerance of 0.00001.

## Separate failure on mul_add_uns

The tracker arm also crashed on `bw18`, outside the 183 timed pairs.
It reproduced with search disabled. A sizing sweep deleted a tree buffer
after moving its last load, then replayed an input edit on the deleted
buffer. The [sizer](../../pass/tmap/design_sizer.cpp) now retires that
definition group from later rewires and resizing. The four-cell
[regression](../../pass/tmap/design_sizer_test.cpp) crashes on the previous
code. The repaired tracker case completed and returned unbounded
`proven-full` against its mapped search-off control.
