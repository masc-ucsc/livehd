# rcpred: the BSYN wire delay model

BSYN estimates the wire delay from a driver to each sink before anything is
routed: at the positions of an earlier placement (`synth.backsynth.def`), and
without one from the [estimated length](../../pass/timing/README.md#wire-sdc-and-placement-ranking)
of each net. The timer, the sizers and `synth.map.spef` see the same equation
(`Wire_sharing` and `Wire_trunk` in `core/wire_estimate.hpp`). Every technology uses it with
the same four constants. Only the technology inputs change, and LiveHD reads
them from the files the flow already has: the LEF files, the Liberty and the
RC file (`synth.wire_rc`, `set_layer_rc` lines). No table in the repo is
keyed by technology.

Code: [backwire.hpp](backwire.hpp) (`Wire_fit`, `Path_wire`),
[wire_profile.cpp](wire_profile.cpp) (derivation and the JSON file),
[geometry.cpp](geometry.cpp) (use on placed nets) and `backsynth_wire_fit`
in [lhd_kernel_synth.cpp](../../lhd/lhd_kernel_synth.cpp). An unplaced net takes the
resistance and capacitance per track only when an extraction deck or `synth.wire_fit`
gives them. The ones derived from the LEF alone are no better than `synth.wire_rc`,
which it keeps then.

## Distances in tracks

Distances are counted in routing tracks, not micrometres. One micrometre of
wire means very different things in ASAP7 and in SKY130. One track is
about the same amount of routing in every node.

* The **pin layer** is the routing layer that holds most signal pin shapes
  of the CORE cells (ASAP7 M1, SKY130 li1, Nangate45 metal1, GT2N M1 whose
  backside layers come first in the LEF, ICsprout55 MET1).
* The **signal pair** is the next two routing layers above it. Short and
  medium nets route there.
* `pitch_x` and `pitch_y` (µm per track) come from the pair: a VERTICAL
  layer gives `pitch_x` and a HORIZONTAL layer gives `pitch_y`.
* `r` (Ω per track) and `c` (fF per track) are the pair's mean RC per µm
  times the mean pitch.
* `via` (Ω) is the via resistance from the pin layer up to the pair and
  across it. It comes from the LEF via definitions and the RC file's
  `set_layer_rc -via` values.

A layer the RC file leaves out takes the nearest characterized layer, the
same pitch first. With no RC file at all, the uniform synthesis wire RC
fills in and the diagnostic says so.

## Equation

For a sink at Manhattan distance `d` tracks from its driver, with `n` sinks
on the net:

```
len   = stretch * d + access_tracks
stacks = k_via + k_turn * (sqrt(n) - 1)
delay = (stacks * via + r * len)
      * (c * len / 2 + C_pin + k_other * C_others + (n - 1) * k_branch * c * len) / 1000   [ps]
```

* `C_pin` is the sink's own pin capacitance (fF).
* `C_others` is the sum of the other sinks' pin capacitances. Before
  placement it is `(n - 1) * C_pin`.
* The first factor is the resistance from the driver to the sink. The
  second factor is the capacitance that resistance charges: half of the
  sink's own wire, its pin, part of the other sinks' pins, and a share of
  their wires.

| constant | value | meaning | leave-one-tech-out range |
|---|---|---|---|
| `stretch`  | 0.99  | routed length over Manhattan distance | 0.96–1.05 |
| `k_via`    | 1.6   | via stacks per driver-to-sink path | 1.51–1.68 |
| `k_other`  | 0.83  | share of other sinks' pin cap behind the shared resistance | 0.79–0.98 |
| `k_branch` | 0.083 | share of other sinks' wire cap per sink | 0.057–0.098 |

The constants barely move when any one technology is left out of the fit,
so a new node needs no refit.

The original fit uses zero for both `access_tracks` and `k_turn`. With
`synth.rcx_rules` and a characterized signal pair, synthesis uses the
deck resistance and estimates wire C with one open side and one neighbor
at the closest tabulated spacing. The model budgets one landing and one
escape per end (`access_tracks=4`), an average of 1.8 stacks per path,
and additional turns (`k_turn=1`). The square-root term approximates
the number of branches along a path across a two-dimensional region.
These are estimates from routed comparisons, separate from the original
fit above. No placement coordinates are needed. The lengths come from
the area of each color, at half density: see
[wire estimates](../../pass/timing/README.md#wire-sdc-and-placement-ranking).
`synth.wire_spread=none` packs the cells of a net together instead.
For density estimates, the SPEF builder budgets the unshared fraction
`1 - k_other` of that length per expected turn, up to one extra tree.
A supplied fanout length table already accounts for routing detours.
After placement, RCX charges a full stack at each cell pin and no stack
at a top-level terminal.

## Querying a driver and one sink

`fit.predict(x0, y0, x1, y1, pin_ff, fanout, other_ff)` takes positions in
microns. It returns the stretched distance in tracks, path resistance in
ohms, wire capacitance in fF and predicted delay in ps. Fanout counts
all sinks and defaults to one. Omit the sum of the other pins' loads to
use like loads. A known sum of zero is distinct from an omitted sum.

`synth.map.spef=PATH` writes the prediction before placement. The same footprint,
utilization and Liberty fanout estimate as synthesis timing supplies the
total length. Dividing by the square root of fanout recovers the estimated
endpoint distance. Half goes on each axis. The common trunk carries
`k_other` of the resistance. Each leaf carries `k_branch / k_other` of
the path's wire capacitance, and the junction capacitance supplies the
remaining wire delay. The driver holds the unused balance of the total
metal capacitance. It affects the cell load without changing the branch
Elmore moments. For very large fanout, if the equivalent branches and
half a path of driver capacitance exceed the metal budget, their sum
replaces the square root of fanout as the length divisor. With each
library load applied once this gives the
equation above, even for unequal pin loads. A point-to-point connection
uses a single pi section. See [physical snapshots](../../pass/place/README.md#parasitic-extraction).

The [PicoRV32 ASAP7 study](rcpred_picorv32.md) compares predicted and
extracted SPEFs, including fanout and the tails of the load errors.
The [Rocket and PicoRV32 comparison](rcpred_rocket.md) separates within-color
and cross-color paths, tests transfer across designs and checks detailed
extraction against OpenRCX and RustRCX.

## Custom fits outside the repo

`synth.wire_fit=FILE` names a JSON file. Its members replace the derived
values. If it sets all five technology members, LiveHD derives nothing,
and the LEF, Liberty and RC files are not read for the wire model.
Proprietary data can therefore stay in a file the flow owns; nothing of
it needs to be in LiveHD.

```json
{
  "pitch_x_um": 0.036, "pitch_y_um": 0.036,
  "r_ohm_per_track": 1.486, "c_ff_per_track": 0.00609, "via_ohm": 34.4,
  "stretch": 0.99, "k_via": 1.6, "k_other": 0.83, "k_branch": 0.083
}
```

* Technology members: `pitch_x_um`, `pitch_y_um`, `r_ohm_per_track`,
  `c_ff_per_track` and `via_ohm`.
* The model members are `stretch`, `k_via`, `k_other`, `k_branch`,
  `k_turn` and `access_tracks`.
* Optional `ware_stretch` contains positive length multipliers for
  generated local nets in `synth.map.spef`, as described below.
* Members whose names start with `_` are comments and are ignored.
* Any other member, a negative or non-finite value, or a pitch that is not
  positive is an error.

A run with `synth.map.spef` or `synth.backsynth.def` writes the fit it used to
`<workdir>/synth/wire_fit.json`. That file is a starting point for a custom fit and records where each value came
from (`_source`, `_pin_layer`, `_pair`). The `backsynth-wire-fit` outcome
record reports the source, the pair and the technology values.

## Local wires in generated blocks

The optional `ware_stretch` object scales the total predicted length
before constructing the synthesis SPEF tree. Only nets with a generated
driver and all sinks generated in that same occurrence qualify. A port,
inserted fanout buffer or a different instance at the other end keeps the
ordinary estimate. This affects the synthesis snapshot and timing that
uses it. Placement, routing, the technology RC table and the fixed via
term are unchanged.

Keys are driver roles. Use `storage`, `hold`, `dec`, `rd` (all read ports),
`input`, `pp`, `csa`, `cpa` or `cla` for single-sink nets. Append `_multi`
for multiple sinks. Each missing key means 1. For example,
`{"ware_stretch":{"rd":1.1,"storage_multi":1.2}}` scales single-sink read nets
and multiple-sink storage outputs independently.

Generate a partial fit from an **untuned** synthesis snapshot and the
same design's global or detailed route.

```sh
python3 synth/bsyn/fit_ware.py synth.spef gr.spef --out ware.json
```

Supply `--set synth.wire_fit=ware.json --set synth.map.spef=predicted.spef`
on a separate run. Keep the same unplaced length model when comparing.
The script matches a unique driver and complete sink set on both sides,
using the hierarchy normalization in `compare_spef.py`. It skips changed
or ambiguous nets. For each role with at least 32 positive measured and
predicted RC pairs, it takes the median routed/predicted ratios of net
capacitance and maximum path resistance. The multiplier is the median
of those two ratios and 1, clipped to [0.5, 3]. This chooses the smaller
correction when both agree on direction and leaves a disagreement alone.
Only dimensionless factors travel to a new library. Check errors again on
a different placement or design before adopting a fit.

## How the model was fit

**Data.** The reference was 14 routed designs in five technologies, about
500k driver-to-sink pairs:

* ASAP7: picorv32, sha256 and aes.
* Nangate45: picorv32, sha256, aes and tinyRocket.
* SKY130 HD: aes, ibex and sha256.
* GT2N: picorv32 and sha256.
* ICsprout55: picorv32 and sha256.

The aes, ibex and tinyRocket designs come from the OpenROAD regression
flows. The rest come from a yosys plus minimal OpenROAD flow (placement,
CTS, global and detailed route).

**Reference delays.** The reference delay for each pair is the Elmore delay
of the routed tree:

* The tree is the detailed-route DEF geometry.
* Wire RC comes from the per-layer RC file, and via resistance from the
  per-via values.
* A pin attaches to the nearest node on the lowest layer within 10 µm.

OpenRCX parasitics were available for the ASAP7, Nangate45 and SKY130 flows,
and they validate this geometry reference:

| technology | RMS of log(geometry/rcx) | median ratio |
|---|---|---|
| ASAP7 | 0.18 | 1.15 |
| Nangate45 | 0.08–0.10 | 0.97 |
| SKY130 HD | 0.25 | 0.89 |

Net capacitance agrees with rcx within 7%. The SKY130 gap comes from the RC
file: rcx path resistance is about 1.33 times the `set_layer_rc` value.

Nets with more than 64 sinks were left out. Those are unbuffered nets,
such as a 1807-sink net in the ASAP7 sha256 run, that BSYN would buffer
first.

**Fit.** The fit minimizes the squared error of log(predicted/reference)
over every pair, with each technology weighted equally. All technologies
share one set of constants. It was also run leaving one technology out and
scoring that technology with the other four's constants.

## Results

RMS of log(predicted/reference) per sink pair. 0.35 means a typical error
of about 40%.

| technology | old model | new, left out of the fit | new, final constants | median ratio | top 10% delay RMS |
|---|---|---|---|---|---|
| ASAP7 | 0.94 (7 nm table) | 0.38 | 0.37 | 0.90 | 0.50 |
| GT2N | 1.8–2.0 (µm fallback) | 0.50 | 0.45 | 1.10 | 0.48 |
| ICsprout55 | 1.8–2.0 (µm fallback) | 0.44 | 0.43 | 0.94 | 0.45 |
| Nangate45 | 1.8–2.0 (µm fallback) | 0.35 | 0.35 | 0.97 | 0.37 |
| SKY130 HD | 0.68 (130 nm table) | 0.43 | 0.42 | 0.90 | 0.49 |

The unplaced form, where `C_others` is `(n - 1) * C_pin`, adds 0.01–0.04 to
each RMS.

Scored against rcx instead of the geometry reference, the final constants
give 0.35 for ASAP7, 0.36 for Nangate45 and 0.49 for SKY130 HD. The SKY130
median ratio is 0.81 because of the RC file resistance gap above.

## What did not help

* **Upper-layer mix for far nets.** Long nets do move up: the upper-layer
  share starts at 100–300 tracks in every technology and reaches 30–40%.
  But a length-dependent mix of pair and upper RC improved RMS by only
  0.01–0.03, and its constants changed from one technology to the next. A
  critical-length threshold `sqrt(2 R_drv C_in / (r c))` did not line up
  across nodes either: it ranged from 289 to 1559 tracks. The model keeps
  the signal pair.
* **A Liberty gate (FO4).** The inverter input capacitance as the load of
  the other sinks fit worse than the sinks' own pin capacitance. With the
  latter, the model needs nothing from the Liberty beyond units.
* **Shared-resistance fractions and a net-span term.** Their fitted values
  were at or near zero.

## Reproducing

The scripts and data live outside the repo
(`/lscratch/renau/domplace_runs/rcpred` on the development machine).

* `tools/run5.py`: the yosys plus OpenROAD flows.
* `tools/extract.py` and `tools/extract_geo.py`: rcx and geometry references.
* `tools/techs.py`: the technology profiles.
* `tools/itf2rc.py`: makes the ICsprout55 RC file from its ITF and captab.
* `tools/final.py`: the fit and the tables above.
