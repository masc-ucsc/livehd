# LiveHD native simulation

`lhd sim` compiles the source files, selects a test from the post-uPass LNAST
and prepares the DUT kernels. The LLVM testbench emitter takes the selected
test roots and prepared DUT descriptors. `--setup-only` writes the native
objects and metadata. `--run-only --workdir DIR` loads them directly.
`--list-tests` reads source declarations so it can report defaults when a DUT
cannot compile.

| Package | Responsibility |
| --- | --- |
| `sim/driver` | Launch the runtime, replay observations, tune simulation and generate fuzz harnesses. |
| `sim/dut` | Choose DUT roots, preserve observed state and prepare kernels with the shared `pass/lnast_llvm` emitter. The descriptor target defines the saved interface and state layout. |
| `sim/tb_llvm` | Lower ordered test effects and runtime parameters to LLVM using uPass ranges and the prepared DUT interfaces. Emit native test objects for normal execution and trace replay. |
| `sim/runtime` | Load the prepared image and execute tests. Bazel packages the executable at `//lhd:lhd_simrt`. |
| `sim/observe` | Resolve observation queries and format replay results. |

`drv.tb.json` identifies the testbench and the DUT stems used by its tests.
Each `<stem>.dut.json` names the DUT's native objects, port widths, state word
offsets and kernel schedule, and records each memory's state layout and the
version of the rule that computed it (`layout_version`). `--setup-only` can
pass its descriptors directly to the emitter. Disk readers use the saved DUT
list to locate and validate the descriptors, and refuse an older schema or an
unknown layout version by name.

The native state ABI and the array layout rule live in `//core:sim_native_abi`
(`Native_array_layout`, versioned by `native_layout_version`). Readers take a
memory's layout from the descriptor, not from their own copy of the rule.
The shared kernel emitter also supports the standalone `lhd pass lnast-llvm`
command, which writes the same descriptor (`kernel.dut.json`, through
`describe_kernels` and `write_dut`); `lnast_llvm_run` reads it.

[`sim/formats`](formats/README.md) lists every simulation file format, native and Lean.

## Kernel learning

With a named `--workdir W`, `--set sim.learn=on` collects missing kernel
counts in `W/sim/eval_kernels.txt`. Run the same design again with the default
`sim.learn=auto` to use existing counts for branch weights and hot-first JIT
layout without adding counters. `sim.learn=off` and `lhd.incremental=false`
disable automatic profile use and collection. Explicit `sim.eval_counts=true`
still requests instrumentation. The `sim.tune.*` options select reusable
performance settings such as `sim.tune.region`.

## Developer event trace

Set `LHD_SIM_EVENTS` before launching `lhd` to append diagnostics to an
existing regular file by absolute path. Use a private file on a filesystem
with atomic append and start with an empty file for each independent run.
Leave the variable unset for normal simulation. Both the compiler and
`lhd_simrt` inherit the setting. For example, with a prepared work directory
and its matching inputs, prefix the usual command with the variable.

```bash
events=$(mktemp "$PWD/sim.events.XXXXXX")
LHD_SIM_EVENTS="$events" bazel-bin/lhd/lhd sim "$@"
```

Each line contains an event name, process ID and three decimal fields.
Unused fields are zero. The append order records what the processes reported.
A child can start writing before its parent logs the child's PID.

| Events | Fields in order |
| --- | --- |
| `fork_request`, `sync`, `writer`, `metadata`, `complete` | Cycle |
| `forked` | Cycle, child PID |
| `state.bin`, `frame.bin` | Cycle, 64-bit word count |
| `remove`, `publish` | Cycle, filesystem error code |
| `reap` | Child PID, successful exit flag |
| `prune` | Removed cycle, retention limit, filesystem error code |
| `restore` | Selected cycle (zero for cold start), target cycle |
| `plan`, `observed` | Interval count, job limit for `plan` |
| `start` | Interval index, first cycle, last cycle |
| `finish`, `merge` | Interval index, first cycle, cycle count |
| `unit_hit`, `unit_parse` | Unit name, source and semantic fingerprints |
| `object_hit`, `object_invalid`, `object_miss`, `object_write` | Observation object flag, key and content fingerprints |

This debug stream is best effort. Missing writes leave the simulation result
unchanged. Consumers should check completeness and compare the external
artifacts. Fingerprints are diagnostic identifiers and can collide. Cache
validation still compares the original keys and contents. See
`//lhd/tests:lhd_sim_events_test` for a complete restart example.

## Optional clock gates

For a register with a whole-word unknown arm, compare the same stimulus
under these settings. The [fill pass](../pass/enableopt/README.md#optional-clock-gates)
describes which registers qualify. All settings are opt-in.

| Setting | Action on an eligible edge |
| --- | --- |
| `--set compile.clock.optional_gates=keep` | Apply the optional guard P. |
| `--set compile.clock.optional_gates=split` | Apply P independently to each translated word. |
| `--set compile.clock.optional_gates=bits` | Apply P independently to each splittable register bit. |
| `--set compile.clock.optional_gates=bypass` | Ignore P and use the known data. |
| `--set sim.clock.random_bypass=true --seed 1729` | Apply P or bypass it, using one seeded choice per gate instance. |

The last setting enables `keep` during setup unless you specify `split` or `bits`.
With `split`, two words using the same optional condition have separate
random streams. With `bits`, the split lanes within a word also have independent
streams. The private DUT adds one
32-bit state word per optional gate on a positive-edge root clock. On each
edge admitted by the required enable E, all sinks use the high bit of the
old word for bypass and the stream advances, even if P is high. A stopped
parent or a combinational settle leaves the word unchanged. Ordinary flop
enables and reset priority still apply. The seed controls these words even
with `sim.init_zero=true`. Checkpoints include them.

`--run-only` inherits the setup mode. Rerun setup to change modes. An
imported LGraph must still contain the unknown arms or optional pins for
randomization to exercise them. A mapped gate with only E stays required.

## Native and Lean simulators

`lhd sim` and the Lean simulators (`cert_run`, from the certificate `pass.lean`
exports) run the same design, and these pieces keep their runs comparable:

- **One name per state element.** `graph/sim_names.hpp` holds the rules
  `lhd sim` names registers and memories by. `pass/lg2lnast` and the Lean
  exporter both call them, and `<top>_io.json` records each flop's and memory's
  `lhd sim` name as `sim`. `lhd_ckpt import-lhd` matches a native checkpoint to
  the certificate by these names, hierarchical designs included.
- **One VCD layout and the trace instants.** `cert_run vcd:` writes the layout
  `lhd sim` writes ([vcd.md](formats/vcd.md)); [trace.md](formats/trace.md)
  says when each trace record is sampled (Lean's `STEP` lines before the clock
  edge, native records after it).
- **A cross-check.** `pass/lean/tools/scripts/sim_compare.py stim` turns an
  `lhd sim` VCD into `cert_run`'s `stim v1` inputs, and `sim_compare.py diff`
  reports the first cycle where a native and a Lean run differ. The quick tier's
  `sim_compare_test` runs one design both ways.
- **One memory-port numbering.** `graph/memory_ports.hpp` numbers a memory's
  ports for lg2lnast, `inou/cgen` and the Lean exporter.
- **What an engine is.** The Lean engines (the RTL routes' `Engine σ`, LIFT's
  `IsaEngine`) map into one core structure, `Sim.Engine_Core`
  (`formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`), with one lockstep
  harness for all of them (`Sim/Engine_Lockstep.lean`).
  [engine-interfaces.md](formats/engine-interfaces.md) relates it, field by
  field, to this folder's `Native_state_image` and `Rt` ABI.

Loop unrolling, reduction lowering, hierarchy and some memory-port refusals
differ between the two flows on purpose, and a read during a write that the
design leaves undefined may read differently in each: item 5 of the
[duplication list](formats/README.md#known-duplication) says what and why.

## Fixed testbench iteration

Use `tick` to advance through cycles. A fixed `for` loop in a test expands
during elaboration, including inside `tick`. The expansion limit is 4096
iterations across the test, counting nested iterations. Assignments execute
in order. In a typed tuple pack `(lo, hi)#[..]` the first element occupies
the low bits. The lane widths come from the same layout as the design.

Within `tick 320`, the guard `clock >= 80 and clock < 144` restricts a
poke of `7 - (clock-80)/8` to 0 through 7. Clock bounds are local to the
branch. Sized casts still check the full range of independent operands.

## Integer widths

Testbench integer ranges are inferred or bounded at compile time. Integer
test parameters require explicit types because runtime arguments can override
their defaults. A local whose range cannot be bounded needs a type annotation.
A saved unsigned shift count may have a much wider type than its values.
When a left shift otherwise has no finite bound, the analysis retries with
the union of every store to that local. This includes initial values,
holds and conditional updates. An unrestricted write prevents narrowing.
Runtime parameters always retain their declared bounds.
The LLVM carrier and native storage widths preserve the value's logical width
and signedness, including for integers wider than 64 bits.
