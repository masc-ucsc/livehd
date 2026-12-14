# Crossing color boundaries on four lhdsuite CPUs

Enabling crossing produced byte-identical Verilog on all four CPUs.
BSYN found **no eligible cross-color window** among 687 windows on the
four default partitions. All 20 installed edits were local. The scheduler
examines up to 12 worst endpoint paths per round. Crossing currently
requires a direct one-bit connection between two singly instantiated
sibling colors and a stable Boolean binding on both sides. A zero count
does not tell us whether the sampled paths stayed local or a boundary
failed one of those checks.

## Setup slack at 1 GHz

Higher WNS is better. Times are in ps. The last two columns compare
the final BSYN result with the native USYN seed.

| Design | ABC WNS | USYN WNS | Local BSYN WNS | Cross enabled WNS | Gain | Standard-cell area change (µm²) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Minion, partial timing | −172.36 | −135.95 | −116.43 | −116.43 | +19.52 | +0.25 |
| PicoRV32 | +423.33 | +435.10 | +453.15 | +453.15 | +18.05 | +0.25 |
| BOOM, automatic multiplier | −578.45 | −953.05 | −917.20 | −917.20 | +35.85 | +0.26 |
| Rocket | +62.77 | −20.40 | +110.10 | +110.10 | +130.50 | +6.14 |

PicoRV32 and Rocket have fresh ABC and native USYN references. Both
warm BSYN graphs returned unbounded `proven-full` against mapped USYN
using the Liberty logic models. This comparison starts at the mapped
seed. It does not prove equivalence to RTL.

For Minion and BOOM, USYN is the current BSYN seed and ABC comes from
the [earlier sweep](lhdsuite_asap7.csv). These two designs have no fresh
equivalence verdict in this comparison. Minion has 716 unresolved items,
1,959 loop cuts and 12 unmapped logic nodes. Its WNS is a
diagnostic, unsuitable for inferring frequency. BOOM still trails ABC
with automatic multiplication. The earlier explicit carry-save result
(−218.32 ps) used a different generator and is outside this comparison.

## Runtime and unchanged-input replay

Times are seconds. The two search columns isolate backward synthesis
within the cold runs. Warm time includes rebuilding the hierarchy and
timing it again. The inputs were unchanged, so these runs measure reuse.
The [two-color regression](cross_color_smoke.py) separately checks edits
on either side of a boundary.

| Design | Local wall | Cross wall | Local search | Cross search | Warm wall | Logical hits | Mapped hits | Edits replayed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Minion | 474.43 | 472.45 | 109.34 | 108.57 | 231.05 | 332/345 | 5651/5677 | 2/2 |
| PicoRV32 | 16.04 | 14.78 | 2.75 | 2.57 | 5.01 | 2/2 | 50/50 | 3/3 |
| BOOM | 458.05 | 463.27 | 81.20 | 82.10 | 200.21 | 220/220 | 2311/2315 | 2/2 |
| Rocket | 41.26 | 41.11 | 5.68 | 5.73 | 11.74 | 9/9 | 189/191 | 13/13 |

All four warm runs reproduced the cold Verilog exactly. All 32 mapped
misses reported zero gates. Minion's 13 logical misses were recorded as
credit misses. The earlier Rocket run under full regression load took
108.2 s cold and 26.1 s warm, with the same 13 edits and +110.10 ps WNS.

## Does cutting PicoRV32 into smaller colors help?

No. The best fine partition still lost 126.39 ps of WNS and used
120.52 µm² more area than the coarse cover. The dominant difference was
already present before backward search. Every pair below produced identical
Verilog with crossing disabled and enabled.

| Partition | Soft gate limit | Seed WNS | Final WNS | Area µm² | Cross windows | Cross edits |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Coarse | 30,000 | 435.10 | 453.15 | 1,389.85 | 0 | 0 |
| Fine | 4,000 | 270.60 | 326.76 | 1,510.37 | 0 | 0 |
| Fine | 2,000 | 215.05 | 261.22 | 1,531.23 | 5 | 0 |
| Fine | 1,000 | 168.93 | 244.80 | 1,580.16 | 3 | 0 |
| Fine, larger budget | 2,000 | 215.05 | 274.88 | 1,531.20 | 6 | 0 |

The 2,000 limit with `synth.partition=fine` is lhdsuite's incremental
configuration. Increasing the limits from 80 calls, 4 rounds and 4 million
credits to 240 calls, 8 rounds and 12 million credits gave both arms the
same additional 13.67 ps from one more local edit. Both reached the
512-window limit. The 1,000 and 2,000 cases each retained one over-limit
fanout net from the seed.

There is a replay limitation at 2,000. The default-budget cold run
committed three local edits. Both builds warned `backward-cache-binding`
for transaction 2 and saved no edits because a stable support binding was
missing. Replay alone therefore returned the +215.05 ps seed despite
41/41 logical and 277/280 mapped hits. Both `replay=resume` and a normal
warm search regenerated the +261.22 ps result byte for byte.

## Reproduction and limits

* Used LiveHD `75502f88e` plus the working-tree cross-color changes,
  lhdsuite `1fbeee2` and the [six-master ASAP7 setup](lhdsuite_asap7.md#method).
  Each design used its own 1000 ps SDC, SRAM mapping with a 257-bit
  threshold, six jobs, a 7 nm wire estimate and no area limit. PicoRV32
  used `picorv32_top`, the two files in its Verilog list and the suite's
  `-Dassert(assert_expr)=` definition. All four used the default coarse
  partition unless marked fine. No placement or routing.
* The optimized production binary (`d048e56e9537d544`) ran
  `synth.mapper=bsyn` with the native USYN seed, upstream search and
  `pass.usyn.tmap=native`. For the local control (`2abd499a92ef061f`),
  a temporary Clang file overlay disabled only the call to search a
  two-cell boundary in `Scheduler::run`, including its work charge.
  The binaries used separate empty workdirs with incremental caching
  enabled. No new CLI option is needed.
* [Raw rows and Verilog SHA-256 digests](cross_color_asap7.csv) include
  the runs on these binaries. `off` and `on` refer to crossing eligibility.
  Cold runs used `synth.backsynth.replay=off`. Warm runs used the same
  inputs and workdir with `replay=only`. The extra PicoRV32 runs used
  `resume` and then `off` again (repeat). The ABC and USYN reference runs
  used incremental caching disabled. Wall times include Verilog emission.
  Runs overlapped on an 18-CPU, 64 GiB machine. Small time differences
  between runs do not establish a speedup.
* WNS, TNS, cells and total area come from the final unplaced fast timing
  report. The seed WNS and standard-cell area delta come from the search
  timer. The latter excludes SRAM area.
  Window counts can include repeated visits to the same boundary.
