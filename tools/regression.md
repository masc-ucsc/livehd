# Regression groups

`bazel test --config=all -c opt //...` runs both complete test groups.
`--config=frontend` covers language readers, IR, simulation and logic passes;
`--config=backend` covers physical data, placement, timing and routing.
Synthesis and shared driver tests belong to both groups. Each selection retains
both representative smoke sets. Plain `bazel test //...` runs those smoke sets.
The wrappers in `tools/regression.bzl` preserve existing test attributes and tags,
add domain tags, and select named integration checks plus a stable 10% sample
as smoke tests. They never change test timeouts or resource requirements.

Tests tagged `scalability` are the exception: they get no domain tag and are
never sampled as smoke, so only `--config=all` runs them. Each one is a
scalability contract for the passes that must be linear (pass.upass,
lnast.tolg, pass.aegraph, pass.bitwidth, Verilog cgen): it generates
synthetic LNAST and LGraph inputs in C++ at 1x, 4x and 16x size, runs the
passes in-process, and fails when a pass grows faster than linear
(`//lhd/tests:scalability_test`). Aggregate new linear passes into it rather
than adding tests.

Tests tagged `pnr-full` get the same treatment: slow, generic place-and-route
checks that run a whole flow on a generated design (ten seconds or more) and are
not the important ones of their group (the colour resynthesis and cone checks, the
GUI explore and centroid checks, the instance, attribute and SRAM synthesis
smokes, the usyn placement variant, the chunks and gate smokes, and the larger
regularity cases). They run under `--config=all`, or alone with
`bazel test -c opt --test_tag_filters=pnr-full //...`; the frontend and backend
selections and the smoke sample skip them. Tag a test this way when it is generic and
slow; keep the one that guards a feature's contract in the normal selections.

Tests tagged `qor` (`synth/qor`) are quality-of-result targets: synthesis must
match or beat a known result, and a test may fail until the tool improves.
They get no domain tag, are never sampled as smoke, and every selection skips
them, `--config=all` included. Run the category with
`bazel test -c opt --config=qor //synth/qor:all`. See `synth/qor/README.md`.

`python3 scripts/regression.py -- -c opt` selects groups from staged, unstaged
and untracked changes. CI uses `--base REV --head HEAD`. Deleted paths and both
sides of renames count. Shared/unknown paths, missing history and an empty change
list select both groups. Use `--all`, `--frontend` or `--backend` for explicit
selection; `--dry-run` prints the command without executing it.

Optional independent simulator checks require iverilog, vvp, Verilator and ninja:

```sh
bazel test --config=all -c opt --test_env=LHD_EXTERNAL_SIM=1 --test_env=PATH //...
```

CI job logs are readable only by repository admins, so the workflow writes a
build-event file (`--build_event_json_file`) and `scripts/ci_test_report.py`
turns it into one public annotation per failing test (label plus log tail), a
job-summary table, and a `failed-test-logs` artifact. Run it locally the same
way: `scripts/ci_test_report.py bep.json`.

Keep Bazel's CPU/memory scheduling automatic and inspect test runtimes. The
300-second timeout is a hang guard, not a performance target. See `AGENTS.md`
for coverage, contract and simulator requirements.
