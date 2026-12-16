# Technology and shared RTL

* [lhdfake2n](lhdfake2n/) generates matching synthetic Liberty, LEF, DEF and Verilog views for regressions. Its renamed view exercises name independence.
* [rtl](rtl/) contains reusable Verilog operators, memory models and the [fluid stages](rtl/fluid/). The Bazel targets are `//tech:rtl`, `//tech:cgen_memory_rtl` and `//tech/rtl/fluid:fluid_rtl`. The older `//ware:cgen_memory_rtl` label resolves to the same files.
* [synth/ware](../synth/ware/) owns circuit generation, matching, pricing and layout algorithms. Shared Verilog sources have a single home under `tech/rtl`.

## Inputs

Supply cell functions, pin timing and area through `synth.liberty`. Supply sites, master geometry, routing layers and vias through `synth.lef`. The router follows connected metal layers starting at the signal pins. Use `synth.route.layers=LOW:HIGH` when the signal route must stop below other metals.

```sh
lhd synth chip.v --top chip --workdir work \
  --set synth.liberty=cells.lib --set synth.lef=tech.lef,cells.lef \
  --set synth.sdc=chip.sdc --set synth.place=true --set synth.route=true \
  --set synth.wire_rc=layers.tcl --set synth.dr.spef=chip.spef
```

With `synth.wire_rc=auto`, LiveHD derives interconnect estimates from the supplied technology. A file of literal `set_layer_rc` and `set_wire_rc` entries supplies characterized values. Use `synth.rcx_rules=extraction.rules` for calibrated extraction or `synth.route.timing_coupling=layers.json` for a per-layer coupling model. See [parasitic extraction](../pass/place/README.md#parasitic-extraction) for units and stage outputs.

## Optional physical policy

Layer reservations, tap spacing and power-grid design often need decisions beyond the geometry in a standard LEF. Include a small extra LEF in the same list, for example `--set synth.lef=tech.lef,cells.lef,policy.lef`. One `LIBRARY LHD_POLICY` property describes the policy for this input set. There is no global registry or selection by site or cell name.

This routing-only example uses the metal and cut names of the synthetic fixture.

```lef
VERSION 5.8 ;
PROPERTYDEFINITIONS
  LIBRARY LHD_POLICY STRING "NAME lane; IO M2 M3; ROUTE M1 M2 C1 M3 C2 M2 M3 M4 M5; CAPACITY 0 0 0.2;" ;
END PROPERTYDEFINITIONS
END LIBRARY
```

Separate records inside the string with semicolons. Lengths are in microns. Supply `NAME`, `IO` and at least one of `ROUTE` and `GRID`. Keywords are case sensitive.

| Record | Meaning |
| --- | --- |
| `NAME id` | Policy identifier within this input set |
| `IO horizontal vertical` | Preferred edge pin layers |
| `ROUTE pin escape cut branch branch_cut layers...` | Pin access and branch stack, followed by the allowed signal layers in order, beginning with the escape and branch layers |
| `TRACK layer x_offset x_pitch y_offset y_pitch` | Repeat for each preferred track pattern. Imported DEF tracks take precedence. An explicit `synth.place.tracks` file replaces both. |
| `CAPACITY internal external adjustment` | Internal and external pins per site and the fraction of routing capacity held back. Zero pin limits leave those limits unset. |
| `PARTIAL_TRACKS` | Charge short power shapes by covered length in the steering route |
| `HOLD_BUFFER master` | Preferred pre-route hold buffer |
| `TAP master distance row_halo` | Well-tap master, insertion distance and row halo |
| `GRID id pin_layer power_net ground_net rails...` | Native grid with followpin layers. Also supply `TAP`, `POWER` and `GROUND`. |
| `POWER pins...`, `GROUND pins...` | Supply pin names on the masters |
| `STRIPE layer width spacing pitch offset` | One periodic strap family |
| `CONNECT lower upper` | A via stack between two supply layers |
| `MACRO halo orientations...` | Begin a macro grid for the listed DEF orientations or `ALL`. Append `OVER_BOUNDARY` for boundary coverage. |
| `MACRO_STRIPE`, `MACRO_CONNECT` | Like `STRIPE` and `CONNECT`, scoped to the preceding macro grid |
| `REFERENCE file revision` | Optional provenance for the grid |

The [test policies](../inou/lefdef/tests/policy.hpp) exercise staggered tracks, rotated macro grids and distinct supply pins. They are linked only into tests. Existing runs which relied on a built-in profile must supply these choices explicitly, particularly when requesting native power-grid construction.
