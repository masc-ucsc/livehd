# VCD: one layout for `lhd sim` and `cert_run`

Both simulators write waveforms in one layout: `lhd sim`'s replay (`--set sim.vcd=true`,
`--vcd-from`, `--vcd-to`, `--vcd-on-fail`) and `cert_run vcd:<file>` (the Lean simulators). The
layout is `lhd sim`'s; the Lean writer follows it. A native and a Lean VCD of one design, run on
the same inputs, then hold the same variables under the same names and the same values at the same
times, so they compare cycle by cycle (`pass/lean/tools/scripts/sim_compare.py diff`, [trace.md](trace.md#comparing-a-native-and-a-lean-run)).

This page is written from the code. When the two disagree, the code is right: fix this page.

## Code

| Role | Code |
| --- | --- |
| Native writer | `vcd_begin`, `vcd_sample` and `vcd_id` in [`sim/runtime/lhd_sim_llvm_rt.cpp`](../runtime/lhd_sim_llvm_rt.cpp); `trace_cb` calls `vcd_sample` after each step of a replay of `drv.tb.trace.o` ([tb.md](tb.md)); `Vcd_merge` joins the replay's intervals in cycle order. `run_replay` names the files. |
| Lean writer | `Vcd.create`, `Vcd.sample` and `vcdId` in [`pass/lean/tools/HDLProof/Run/Vcd.lean`](../../pass/lean/tools/HDLProof/Run/Vcd.lean); `cert_run` ([`pass/lean/tools/sim/cert_run.lean`](../../pass/lean/tools/sim/cert_run.lean), `runWith` and `runLoop`) chooses the variables and samples them. |
| Readers | Waveform viewers; [`pass/lean/tools/scripts/sim_compare.py`](../../pass/lean/tools/scripts/sim_compare.py): `diff` (a native against a Lean run) and `stim` (a native VCD's inputs as `stim v1`, below). |
| Tests | `lhd/tests/lhd_sim_vcd_hier_test.sh`, `lhd_sim_llvm_tb_test.sh`, `lhd_sim_observe_test.sh`, `lhd_sim_clock_reset_test.sh` (native); `pass/lean/tools/tests/run_selftest.sh`, check `vcd` (Lean); `pass/lean/tools/tests/sim_compare_test.sh` (both, on one design). |

## Files

- `lhd sim`: `<workdir>/<test>.vcd` for a test with one DUT instance; with several,
  `<workdir>/<test>.<var>.vcd`, one per instance (`<var>` is the testbench's name for it).
- `cert_run vcd:<file>`: the file named, for the one design the certificate holds.

## Layout

```
$date lhd sim $end                     $date cert_run $end
$version lhd_simrt replay $end         $version cert_run <route> $end
$timescale 1ns $end
$scope module <scope> $end
$var wire 1 ! clock $end               the clock variables
$var wire 8 " din[7:0] $end            the other variables
...
$scope module s $end                   a name's dots: nested scopes
$var wire 8 - r[7:0] $end              (`s.r`)
$upscope $end
$upscope $end
$enddefinitions $end
```

- **Outer scope.** One per file. Native: the instance's testbench variable (`t` for
  `mut t = top`). Lean: `top` (a run has no testbench variable). It is not part of a variable's
  name: the comparison drops it.
- **Clock variables** come first, 1 bit each. Native: each of the DUT's clocks (`<stem>.dut.json`
  `clocks`, [dut.md](dut.md)), or one `clock` when it has none. Lean: each clock of the
  certificate's `_io.json` (`clocks`, by ordinal), or one `clock` when it names none. A clock is
  not repeated as an input (the certificate counts a clock as an input too).
- **Variables**, after the clocks:

  | | Native (`dut.json` order) | Lean (`_io.json`) |
  | --- | --- | --- |
  | inputs | every input field (kind 0) | every input that is not a clock, by ordinal |
  | outputs | every output field (kind 1) | every output, by ordinal |
  | state | every register field (kind 2) | every flop whose `sim` is not null, named by `sim` |
  | left out | memories (kind 3), fields named `__unknown*` | memories, flops whose `sim` is null |

  A variable's name is its `dut.json` field `name`, which is a flop's `_io.json` `sim` and a
  port's `name` in both ([dut.md, Identity](dut.md#identity)). A name's dots open nested scopes;
  a writer closes and reopens scopes as the order needs. A register and an output may have one
  name: both are written.
- **Declaration**: `$var wire <bits> <id> <leaf>[<bits-1>:0] $end`, without the range at one bit.
  Ids count from 0 over clocks then variables, written in base 90 from `!`, low digit first
  (`vcd_id`, `vcdId`).
- **Not part of the convention**: the order of the variables and so their ids (a reader matches
  variables by name), the outer scope's name, the `$date` and `$version` text. Natively the inputs
  come in declaration order; the certificate numbers its inputs in name order.

## Time and sampling

Cycle `k` is the `k`-th step of the DUT, from 0 (natively `Rt::period`, the steps taken across
every `tick` block; in Lean the run's cycle number). Times are absolute: a window
(`--vcd-from 42`) starts at `#420`.

```
#<10k>
$dumpvars         first sample only: every variable's value follows
1!                each clock that fires in cycle k
b00001000 #       each variable whose value changed
$end              first sample only
#<10k+5>
0!                each clock that fired
```

A value is `0`/`1` at one bit and `b` with every bit (most significant first, zero-padded to
the width) wider. The Lean writer writes `x` (`bx`) for a value it could not compute (below);
the native writer never does.

**Sampled after the edge.** The values at `#10k` are the state after cycle k's edge, and the
outputs evaluated on that state with cycle k's inputs (the inputs have not changed yet):

- native: `trace_cb` runs after `sim_step_<stem>` (the edge kernels, the commit, the falling edge,
  the settle kernels);
- Lean: the cycle's applied inputs, the next state's flops (`Engine.view`), and the outputs of one
  more step of the engine on the next state with the cycle's inputs (its state is dropped; an
  output it refuses is `x`). Only a run with `vcd:` takes that step.

Natively every clock fires on every step. In Lean a clock fires when the edge schedule says so
(`edges:`, [run.md](../../pass/lean/tools/formats/run.md)); a clock that does not fire in cycle
k is not written at `#10k`.

This is not the instant of a `STEP` line, which is before the edge; [trace.md](trace.md) states
the sampling points of every trace and how they relate.

## The inputs of a native VCD as a stimulus

A native VCD records each input of its instance at every cycle, by its `dut.json` name, which is
the port's `_io.json` name too. `sim_compare.py stim <native.vcd> <top>_io.json` writes them as
`stim v1` for `cert_run stim:<file>` ([run.md](../../pass/lean/tools/formats/run.md)), so a Lean
run takes the inputs an `lhd sim` test drove:

- `at <k> in <ordinal> <width> <value>` for each input that is not 0 in cycle k (an unlisted input
  is 0), the line `cert_run trace:` writes in `inputs.stim`; the ordinal and the width are the
  `_io.json` input's of the same name;
- a clock is left out (the edge schedule drives clocks), and so is an input with `free_value` (not
  a port);
- an `_io.json` input the VCD does not have, or declares with another width, is refused (exit 2).

`lhd sim` needs no option for it: the VCD is what it already writes (`--set sim.vcd=true`). One VCD
holds one instance's inputs, so a test with several instances gives one stimulus per instance. A
windowed VCD gives the inputs of its window, at their absolute cycles; a run on them starts at the
window's first cycle (from a checkpoint of it, `lhd_ckpt import-lhd`).
