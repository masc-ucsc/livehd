# CLI examples

## Synthesis and placement

Supply the design, top module and Liberty library for mapping and timing.
For timing-driven placement, also supply the design's SDC with its clock period,
the technology LEF, and the cell and macro LEFs in that order.

```sh
lhd synth design.sv --top top --workdir W --stats --set synth.liberty=cells.lib
lhd synth design.sv --top top --workdir P --set synth.liberty=cells.lib \
    --set synth.place=true --set synth.rcx_rules="" --set synth.lef=tech.lef,cells.lef,macros.lef --set synth.sdc=design.sdc
```

## Compile time and memory

```sh
lhd compile design.sv --top top --emit-dir lg:compiled/ --bench
```

Read the summary in `lhd_bench.txt` or open the `lhd_bench.json` trace in Perfetto.

## Fixme tests

```
bazel query 'attr("tags", "fixme", tests(//...))'
bazel test --test_tag_filters=fixme -c opt //inou/prp:all
```
