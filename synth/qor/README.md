# Synthesis quality-of-result checks

Each test here asks synthesis to match or beat a known result. A failure is a
quality gap to close, not a functional bug, so these tests may fail until the
tool improves. They carry the `qor` tag: no default selection runs them
(plain, `--config=frontend`, `--config=backend` or `--config=all`).

```sh
bazel test -c opt --config=qor //synth/qor:all
bazel test -c opt --config=qor //synth/qor:revmap-02_both_xnor2_oai22
```

## Reverse-mapped cases (`revmap/`)

Each case is three files with the same stem, and each `revmap/<case>.prp`
becomes the test `revmap-<case>`. To add a case, add the three files; `BUILD`
picks it up from the file name, as the `inou/prp/tests/equiv` pairs do.

| File | Content |
| --- | --- |
| `<case>.v` | Reference mapping in `//tech/lhdfake2n:base` cells. The header records the reference and the default synthesis result when the case was made. |
| `<case>.prp` | The same logic in Pyrope, one `const` per reference net. |
| `<case>.sdc` | A virtual clock, usually with the reference delay as its period, port delays and optionally `set_load`, `set_driving_cell` or `set_input_transition`. |

[`revmap_check.py`](revmap_check.py) proves that the `.prp` matches the `.v`
with `lhd lec`. It times the `.v` unchanged with `synth.input_mapped=true` and
synthesizes the `.prp` with the default flow. The test fails when synthesis has
a larger area × delay² than the reference, beyond the tolerance. Delay is the
period minus the worst setup slack, so port delays count. Both sides use the
same fast timer and Liberty wire load.

The optional leading comment of the `.prp` takes these tags:

| Tag | Default | Meaning |
| --- | --- | --- |
| `:name:` | none | Informational. |
| `:tolerance:` | `0.01` | Allowed relative excess of area × delay². |
| `:top:` | `top` | Top module of both files. |
| `:set:` | none | An extra `--set key=value` for the Pyrope synthesis (repeatable). |

The current names give the failure mode against the reference when the case
was made, followed by up to three reference cells (`inv` and `buf` stand for
any inverter or buffer):

* `both`: synthesis is larger and slower.
* `slower`: synthesis is slower, at the same or smaller area.
* `bigger`: synthesis meets the clock with slack it does not need, but its
  area grows by more than the delay gains.

### Making more cases

[`revmap_search.py`](revmap_search.py) builds random netlists from lhdfake2n
cells. Families bias the mix toward complex, wide, buffered or high-fanout
logic, or toward skewed and weakly driven inputs. It times the netlist, sets
the clock period to its delay and synthesizes the Pyrope twin. When synthesis
wins, its netlist becomes the reference and the case repeats at the new period
(up to three rounds). A case is kept when synthesis still loses by more than 3%.

[`revmap_polish.py`](revmap_polish.py) runs the default flow twice to check
determinism and proves each kept case. It also synthesizes the case with these
variants: `pass.backsynth.topology=xag|aig`,
`synth.backsynth.cell_work=1000000`, `synth.covers=false`,
`synth.backsynth.delay_exponent=1` and `synth.mapper=usyn`. A variant that
beats the reference replaces it, so each reference is the best mapping found.
Prefer cases where no variant cut area below 90% of the generated netlist.
Otherwise redundant logic was removed, which tests logic optimization rather
than mapping and sizing. [`revmap_export.py`](revmap_export.py) writes a
polished case into `revmap/`.

```sh
bazel build -c opt //lhd //tech/lhdfake2n:base
OUT=/path/runs python3 synth/qor/revmap_search.py 1000 3000 64
ls -d /path/runs/s*/result.json | xargs -n1 dirname > cases.txt
bazel-bin/lhd/lhd pass liberty gensim bazel-bin/tech/lhdfake2n/base/cells.lib --emit-dir lg:/path/cells_lg
CELLS_LG=/path/cells_lg python3 synth/qor/revmap_polish.py cases.txt 64 /path/polish.jsonl
python3 synth/qor/revmap_export.py /path/runs/s3797 35_both_xnor2_oai22
```

Keep run directories outside the source tree.
