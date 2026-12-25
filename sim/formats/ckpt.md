# Native checkpoints (`lhd sim`)

While a test runs, `lhd_simrt` saves its state now and then: the DUT state words, the testbench's
spilled locals, and what the run has reported so far. A later run can then start near a cycle
instead of from power-on (`--restart-cycle N`). Observation (VCD, `--probe`, `--break-when`, state
queries) replays only the intervals between checkpoints that it needs.

This page is written from the code. When the two disagree, the code is right: fix this page.

## Code

All in [`sim/runtime/lhd_sim_llvm_rt.cpp`](../runtime/lhd_sim_llvm_rt.cpp) unless named otherwise.

| Role | Code |
| --- | --- |
| When to save | `checkpoint_cb`, the `Rt::checkpoint` callback of the test object ([`sim/runtime/tb_abi.hpp`](../runtime/tb_abi.hpp)). |
| Writer | `write_checkpoint_files`. `reap_checkpoint` waits for the writer and prunes old checkpoints. |
| Reader | `list_checkpoints`, `compatible_checkpoints` (the checks), `restore_checkpoint` (the load). `main` uses them for `--restart-cycle`, and `run_replay` for observation. |
| Run identity | `main` computes `design` and `args` before each test. |
| Options | `lhd sim --set sim.checkpoint*` (`sim_command` in [`lhd/lhd_kernel_sim.cpp`](../../lhd/lhd_kernel_sim.cpp)) becomes `lhd_simrt`'s `--ckpt-dir`, `--no-checkpoint`, `--checkpoint-min-secs`, `--checkpoint-max`, `--checkpoint-max-overhead` and `--checkpoint-every` ([`sim/driver/run.cpp`](../driver/run.cpp)). |
| Lean reader | `lhd_ckpt import-lhd` (`readSnapState`, `importLhd` in [`pass/lean/tools/sim/lhd_ckpt.lean`](../../pass/lean/tools/sim/lhd_ckpt.lean)) turns one into an `lhdcert-ckpt v1` checkpoint. Its doc: [Importing an `lhd sim` checkpoint](../../pass/lean/tools/formats/ckpt.md#importing-an-lhd-sim-checkpoint). |

## Where

```
<workdir>/ckpt/<test>/c<cycle>/
    state.bin   frame.bin   meta.json   complete
```

- `lhd sim` passes `<workdir>/ckpt` as `--ckpt-dir`. `<workdir>` is `--workdir`, or a new
  temporary directory without it. Checkpoints are on unless `sim.checkpoint=false`.
- `<test>` is the test's name with every character that is not a letter or a digit replaced by `_`.
- `<cycle>` is the decimal cycle the checkpoint was taken at.
- `complete` is empty. A directory without it is not a checkpoint.

## When a checkpoint is taken

- The test object calls `Rt::checkpoint` at the start of a top-level tick iteration, once
  `Rt::ckpt_left` iterations have passed: every `--checkpoint-every` iterations, or 256 when that
  is 0.
- With `--checkpoint-every` above 0, every call saves, except at cycle 0.
- Otherwise a call saves only when `interval` seconds have passed since the last save. `interval`
  starts at `--checkpoint-min-secs` (default 10). After each save it is the larger of that and the
  save's cost divided by `--checkpoint-max-overhead` (default 0.10). So a short run writes none.
- To save, the runtime forks. The child writes the files from its copy of the state and exits; the
  parent keeps simulating. When the fork fails, the runtime writes them itself.
- Before the next save, and when the test ends, `reap_checkpoint` waits for the previous child.
  Then it keeps only the newest `--checkpoint-max` (default 10) complete checkpoints of the test;
  0 keeps them all.
- A replay for observation never writes checkpoints.

## How a checkpoint is written

`write_checkpoint_files` writes `state.bin`, `frame.bin`, `meta.json` and then `complete` into
`c<cycle>.tmp-<pid>`. Only when all four are written does it remove any old `c<cycle>` (an earlier
run's, maybe from other inputs) and rename the new one into place. On any failure it removes the
temporary directory, and the runtime prints `lhd sim: checkpoint write failed in <dir>`.

## The files

- **`state.bin`**: the test's whole state vector, `state_words` + 1 words (the test's
  `state_words` in `drv.tb.json`, [tb.md](tb.md)). Raw 64-bit words, as in memory. Each DUT
  instance's words start at its `base`; each field lies where its `<stem>.dut.json` says
  ([dut.md](dut.md)).
- **`frame.bin`**: the test's spilled locals (`Rt::frame`), `frame_words` words. Raw 64-bit words.
- **`meta.json`**: one JSON object and a newline:

| Key | Type | Meaning |
| --- | --- | --- |
| `cycle` | integer | The tick iteration the checkpoint was taken at. Cycle numbers are absolute. |
| `stmt` | integer | The top-level statement index of that tick (`Rt::resume_stmt` on a restore). |
| `tick_index` | integer | The local clock index (`Rt::tick_index`). With a legacy manifest it is the cycle. |
| `period` | integer | The DUT steps already taken, across all tick blocks (`Rt::period`). |
| `failed_period` | integer | The DUT steps taken by the first failure. The run that starts here sets `Rt::stop_period` from it and from its own `sim.stop_after_fail`. Written only after a failure. |
| `words` | number | The words in `state.bin`. |
| `slots` | number | The words in `frame.bin`. |
| `layout_version` | number | The state layout `state.bin`'s memories follow: `native_layout_version` (1), the same as each `<stem>.dut.json`'s `layout_version` ([dut.md](dut.md#version)). |
| `design` | string | The run's design identity, a decimal hash (below). |
| `args` | string | The run's arguments and parameter values (below). |
| `strings` | strings | The string pool: a string value in the testbench is its position here, counted from 1. |
| `first_failure` | object | The first failed assert so far: `cycle`, `line`, `cond`, `file`, `msg`, `loc`. Written only when there is one. |
| `undefined_errors` | number | The fatal undefined-value checks (invalid reads, memory collisions and false design assertions) hit so far. Each fails the test. |
| `undefined_reported` | array | The undefined-value sites already reported, as `[what, where]` pairs, so a resumed run does not report them again. |

`layout_version` is the only version key. Otherwise a checkpoint is matched to a run by its
identity and its sizes.

## The run's identity

`design` is an fnv1a64 hash, in decimal, over:

1. the bytes of `drv.tb.json`;
2. with a current manifest (`schema_version` 2 or more) and a checkpoint directory:
   - the bytes of `drv.tb.o`;
   - for each DUT, by stem, the bytes of its `<stem>.dut.json`, then of its objects in the
     descriptor's order;
   - the test's name;
   - the test's state words after power-on and the first settle;
   - the seed, and whether `--init-zero` and `sim.unknown_zero` are on.

So any change to the testbench, a DUT descriptor or object, the test, its power-on state (for
example a changed `readmemh` image), the seed or the power-on switches makes older checkpoints
incompatible.

`args` is every `+...` argument as given (order, duplicates, bare flags and empty values kept),
each written as `<length>:<text>`. Then come `;defaults:` and, for each parameter, its name and the
value it took, both in that form.

## What makes a checkpoint compatible

`compatible_checkpoints` looks at the complete `c<N>` directories of the test, newest first, and
skips those past the target cycle. It skips a checkpoint unless:

- `design` is a string equal to this run's identity;
- `words` equals this run's state words, and `slots` its frame words;
- `cycle` equals `N`, and `stmt` is 0 or more;
- `layout_version` is this runtime's (1). A checkpoint written before meta.json recorded it has
  none, and is not used. With `--restart-cycle N`, a checkpoint that passes the checks above but
  not this one is an error, not a skip:
  `checkpoint <dir> records no state layout (no layout_version in meta.json); this run's is
  layout_version 1: rerun without --restart-cycle` (or `has state layout_version <n>`);
- `args` equals this run's;
- `tick_index` and `period` (both 0 or more) and `strings` (all strings) are there. A legacy
  manifest (`schema_version` below 2) may leave all three out;
- `first_failure`, when there, is an object with integer `cycle` and `line`;
- `failed_period`, when there, is an integer;
- `undefined_errors`, when there, is an unsigned number.

Malformed `undefined_reported` pairs are ignored.

With `--restart-cycle N`, the newest compatible checkpoint at or before `N` is used. A checkpoint
whose `args` differ is then an error, not a skip:
`checkpoint simulation arguments differ from this run's (<dir>): rerun without --restart-cycle`.
With no compatible checkpoint the run says `no compatible checkpoint <= N; replaying from cycle 0`.

## How a checkpoint is loaded

`restore_checkpoint` reads `state.bin` and `frame.bin`. Each must hold exactly the expected number
of words; otherwise the restore fails (`could not restore checkpoint <dir>`). Then it sets the
resume point (`Rt::resume`, `resume_stmt`, `tick_index`, `period`, and `stop_period` from `failed_period`) and the string pool. Outside a
replay it also restores the first failure, `undefined_errors` and the reported sites.

The test resumes at that tick and statement: the test object skips the top-level statements before
`stmt` (`Test::emit` in [`sim/tb_llvm/elaborated.cpp`](../tb_llvm/elaborated.cpp)).
