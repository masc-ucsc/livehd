# Synthesis quality-of-result checks

Each test here asks synthesis to match or beat a known result. A failure is a
quality gap to close, not a functional bug, so these tests may fail until the
tool improves. They carry the `qor` tag: no default selection runs them
(plain, `--config=frontend`, `--config=backend` or `--config=all`).

```sh
bazel test -c opt --config=all --config=qor //synth/qor:all
bazel test -c opt --config=all --config=qor //synth/qor:revmap-02_both_xnor2_oai22
```

## Reverse-mapped cases (`revmap/`)

Each case is three files with the same stem, and each `revmap/<case>.prp`
becomes two QoR tests. `revmap-<case>` uses the default mapper and
`ssyn-<case>` selects [SSyn](../ssyn/README.md) with the same inputs
and tolerance. SSyn also has to prove its emitted Verilog against the
Pyrope source. The `ssyn_smoke` functional check runs independently of
the QoR group. To add a case, add the three files. `BUILD`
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
* `wide`: the reference uses an AO, AOI, OA or OAI gate of eight or nine inputs.
  Some sources are chained or factored, so the gate does not follow from their structure.

### Whole-window SAT experiment

[`revmap_sat.py`](revmap_sat.py) is a standalone experiment for these scalar
fixtures. Run from the repository root with a new output directory for each run.
The script declares its Python SAT dependency for `uv`.

```sh
bazel build -c opt //lhd //tech/lhdfake2n:base
uv run synth/qor/revmap_sat.py --out /tmp/depth --depth ref --refine 4
uv run synth/qor/revmap_sat.py --out /tmp/capped --depth ref --fanout ref --refine 4
uv run synth/qor/revmap_sat.py --out /tmp/plain --plain --seconds 60 --depth exact --fanout ref 14 34
```

The Pyrope supplies the target truth tables. The reference Verilog supplies
bounds and a measured score. One incremental SAT instance per design chooses
the active cells, pin connections and output drivers together. Slots can
use earlier outputs, including both outputs of a multi-output cell. Every
port needs a cell driver. Each model is simulated over all input combinations.
Counterexamples add rows to the solver before any mapping is scored.

* `--slots` and `--sites` default to the measured reference cell count and
  area in base-library sites. `--pins` defaults to eight.
* `--depth ref` caps the longest path at the reference maximum, counting
  buffers and inverters. `exact` requires that maximum to be reached,
  `ports` caps each output separately, and a number sets a uniform cap.
  With no flag the only depth bound is the slot count.
* `--fanout ref` caps cell outputs and primary inputs at their respective
  reference maxima. `all` uses the larger maximum for both. A number caps
  only cell outputs. Zero, the default, leaves fanout unrestricted.
  Each connected input pin and each output port counts once.
* `--plain` searches without hints. Otherwise the solver first tries the
  Pyrope operand sets, then shallow or low-fanout alternatives, and finally
  free wiring as budget permits. If the initial wiring fails it can relax
  intermediate operands while retaining primary operands. These hints use
  the source structure, which in this suite often resembles the reference.
* `--refine N` allows up to N extra rounds (default zero). Each reopens
  gates on the fastest candidate's worst LiveHD path, one at a time, with
  room for another cell if the bounds allow. It stops on a delay match or
  when delay stops improving. Each round gets up to `--models 48` equivalent
  assignments and `--seconds 5` of SAT search by default. Timer cutoffs can
  change later models. LiveHD runtime is additional.

`summary.csv` compares the measured reference, BSYN, fastest SAT mapping
and lowest area × delay² SAT mapping. Delay is in ps and the product uses
ns, as in `revmap_check.py`. LiveHD times each distinct mapped candidate
unchanged under the fixture SDC and checks both winners and both baselines
with LEC. These are pre-placement estimates. Each case keeps the netlists,
reports and candidate scores in `summary.json`. `status=timeout` means no
solution was found in budget. `unsat` means the bounded model was exhausted
without a solution. A successful search can have `initial_stop=timeout`
when enumeration ran out of time after finding a solution.

#### Try a cell on a path

`--require MUX4` requires at least one such cell. `--require MUX4@n2_q`
places one in the fan-in of that output. `--require MUX4@i1:n2_q` requires
a path from i1 through the cell to n2_q. Each requirement is independent
and leaves the slot, level, count and pin bindings free. `@worst` uses the
worst BSYN output and `@path` uses both ends of its worst setup path.
These are structural paths through the selected Liberty functions. A path
can be logically redundant or cease to be critical after rewiring.
Use a matched run without the requirement as a control. An infeasible
hint can exclude all solutions even when the original problem is feasible.

```sh
uv run synth/qor/revmap_sat.py --out /tmp/control --plain --models 1 --seconds 60 --depth ref --fanout ref 14 24 34
uv run synth/qor/revmap_sat.py --out /tmp/hint --plain --models 1 --seconds 60 --depth ref --fanout ref --require MUX4@path 14 24 34
```

#### Which structural information makes SAT fast?

For a diagnostic with known structure, add `--profile`. This exposes more of
the reference to SAT, so keep these results separate from free synthesis.
All profiles fix the number of gates at each level. Within a level, `arity`
also fixes the input-count distribution, `cells` fixes the cell inventory,
and `family` lets SAT vary drive strength and output polarity within that
inventory. `levels` alone fixes only the level counts.

`cones` fixes the set of primary inputs structurally reaching each gate.
This includes redundant inputs. The combined profiles `arity-cones`,
`family-cones` and `cells-cones` preserve the pairing between each gate's
property and its input set. SAT still selects individual pins and output
drivers. `--distinct` optionally rules out repeated connections from one
signal to a cell. Compare the first equivalent model with a larger sample.

```sh
uv run synth/qor/revmap_sat.py --out /tmp/first --plain --depth ref --fanout ref --profile family-cones --models 1 14 34
uv run synth/qor/revmap_sat.py --out /tmp/sample --plain --depth ref --fanout ref --profile family-cones --models 128 14 34
```

#### Five-second clause experiments

[`revmap_cnf.py`](revmap_cnf.py) reuses the slot encoder, simulator, timing and
LEC checks above. It discards the Pyrope operand lists. Cases 14 and 34 are
the default. Put case numbers before `--modes` and use fresh output directories.

```sh
out=$(mktemp -d)
uv run synth/qor/revmap_cnf.py --out "$out/control" --modes free pairwise ordered dense
uv run synth/qor/revmap_cnf.py --out "$out/hints" --modes roots arity allow include groups portfolio compact open
uv run synth/qor/revmap_cnf.py --out "$out/orders" --modes portfolio compact open --repeats 5
uv run synth/qor/revmap_cnf.py --out "$out/blind" --blind --modes portfolio compact open --repeats 5
uv run synth/qor/revmap_cnf.py 34 --out "$out/sample" --blind --modes open --repeats 5 --models 64
uv run synth/qor/revmap_cnf.py {01..34} --out "$out/suite" --modes free portfolio
```

The controls use the original slot search (`free`), pairwise at-most-one
clauses, nondecreasing slot levels or every truth row up front. The other
modes infer possible groups of sources from the boundary functions and
temporarily assign outputs to slots. Each proposal has an assumption literal.

| Mode | Additional constraints while the assumption holds |
|---|---|
| `roots` | Output slots only |
| `arity` | Use the smallest available pin count that fits each group |
| `allow` | Forbid sources outside each group |
| `include` | Require each proposed source on at least one pin |
| `groups` | Combine arity, inclusion and exclusion |
| `portfolio` | Try split or replicated logic before the base grouping using all three constraints |
| `compact` | Same proposals, omit redundant exclusions when the required sources fill every pin |
| `open` | Same proposals, retain arity and direct primary input sets, free all internal edges |

The default bounds come from the reference cell count, area, maximum depth
and separate fanout maxima. With `--blind` the reference serves only for
comparison and validation. SAT gets 16 slots, nonbinding area and depth
bounds and uncapped fanout. `--repeats` varies the order of primary inputs in
the SAT selectors after decomposition. `--solver` accepts `g4` (default),
`m22` or `mcb`.

Each case, mode and ordering gets one `--seconds` budget (default 5) for
building proposals, encoding and searching, including simulation. Failed
proposals leave the remaining time for free search. A timeout is inconclusive.
The script times up to `--models` distinct mappings (default 16) and proves
the fastest. In `summary.csv`, `first_s` and `winner_found_s` include setup.
`wall_s` adds candidate timing and winner LEC, excluding shared library and
reference setup. Inspect the per-run JSON for each candidate and `run.json`
for options and file hashes. See the [SSyn results](../../ssynth.md#five-second-search-on-14-and-34).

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
