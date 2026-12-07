# Traces: per-cycle lines and when each is sampled

Two line formats print a design's outputs once per cycle: the Lean simulators' `STEP` lines and
the native flow's `TRACE` lines. They sample at different instants of the cycle: `STEP` before
the clock edge, `TRACE` after it. This page fixes the words for the instants, says which one every
trace and waveform uses, and how two records taken at different instants relate.

This page is written from the code. When the two disagree, the code is right: fix this page.

## Cycles and instants

Cycle `k` is the `k`-th step of the design, from 0: natively `Rt::period` (the steps a test has
taken, across every `tick` block), in Lean the run's cycle number, which `stim v1` and the
checkpoints also use (absolute: a run resumed at cycle c numbers its first cycle c). In cycle k
the inputs `in_k` are applied and the edge takes the state from `S_k` to `S_{k+1}`.

| Instant | State | Outputs |
| --- | --- | --- |
| **before the edge** of cycle k | `S_k` | evaluated on `S_k` and `in_k` |
| **after the edge** of cycle k | `S_{k+1}` | evaluated on `S_{k+1}` and `in_k` (the inputs have not changed yet) |

| Record | Instant |
| --- | --- |
| Lean `STEP k` (`steps.trace`, `cert_trace`, `traceMain`) | before the edge |
| Lean `cert_run` stop conditions (`stop:`, `stop-output`), `lockstep:` | before the edge |
| native `TRACE k` (`lnast_llvm_run`; a Pyrope testbench's `puts` after `step`) | after the edge |
| native VCD at `#10k` (`lhd sim`, [vcd.md](vcd.md)) | after the edge |
| Lean VCD at `#10k` (`cert_run vcd:`, [vcd.md](vcd.md)) | after the edge |
| `lhd sim --probe` rows: an output (`sampled: during_period`) | before the edge |
| `lhd sim --probe` rows, `--break-when`, queries: state (`settled`) | after the edge |

## `STEP` lines (Lean)

```
STEP <k> <out0> <out1> ...
```

Each output's unsigned decimal value, in the certificate's output ordinal order (the `outputs`
of `<top>_io.json` name them), before the edge of cycle k.

| Role | Code |
| --- | --- |
| Writers | `traceLoop` in [`pass/lean/tools/HDLProof/Run/Trace.lean`](../../pass/lean/tools/HDLProof/Run/Trace.lean) (`cert_trace`, `formal/lean/Futamura_Projection_Scripts/cert_trace.lean`, and every per-design trace driver through `traceMain`); `runLoop` in [`pass/lean/tools/sim/cert_run.lean`](../../pass/lean/tools/sim/cert_run.lean) (`trace:<dir>` writes `steps.trace`, one line per applied cycle) |
| Readers | the Lean tests, which compare them line for line between routes and drivers (`pass/lean/tools/tests/run_selftest.sh`, the quick tier's examples) |
| Doc | [run.md](../../pass/lean/tools/formats/run.md); the module comment of `Trace.lean` |

## `TRACE` lines (native)

```
TRACE <k> <name>=<value> ...
```

Each output by its `<stem>.dut.json` name, in field order, as a decimal: a signed output
(`sign`) is printed negative when its top bit is set, an output wider than 64 bits by
`wide_decimal`. After the edge of cycle k.

| Role | Code |
| --- | --- |
| Writers | `lnast_llvm_run`'s `main` ([`pass/lnast_llvm/lnast_llvm_run.cpp`](../../pass/lnast_llvm/lnast_llvm_run.cpp)): one line per cycle after `entry` (edge, commit, settle), on its closed-form stimulus (the header comment). The Pyrope testbench [`pass/lnast_llvm/tests/gen_tb.py`](../../pass/lnast_llvm/tests/gen_tb.py) writes prints the same line with `puts` after `step`, on the same stimulus; `lhd sim` shows it as `<file>:<line>:puts:TRACE ...`. `gen_tb.py --iverilog` writes an Icarus testbench that prints it after the clock pulse. |
| Readers | [`pass/lnast_llvm/tests/lnast_llvm_diff_test.sh`](../../pass/lnast_llvm/tests/lnast_llvm_diff_test.sh): the standalone kernels against `lhd sim` (and Icarus), byte for byte |

`lhd sim` prints no line per cycle by itself: a testbench prints what it wants with `puts`, and a
value it reads after `step` is the after-the-edge value.

## Comparing records taken at different instants

Two records at the same instant compare directly: a native VCD or `TRACE` line against a Lean
VCD, cycle by cycle, by name.

A record before the edge (`STEP`) and one after it are one cycle apart: the outputs after the edge
of cycle k are evaluated on `S_{k+1}` and `in_k`, and `STEP k+1` on `S_{k+1}` and `in_{k+1}`. They
are equal for an output that reads no input in the same cycle (a design all of whose outputs are
such is Moore: `Compiler/Moore`'s `isMoore`, which a `cert_run` with a bus reports as `moore: yes`),
and for any output when `in_{k+1} = in_k`. So `STEP k+1`
compares with the native record of cycle k on those outputs only; for the others compare the
VCDs, which `cert_run vcd:` samples after the edge.
