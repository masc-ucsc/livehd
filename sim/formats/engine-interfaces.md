# Engine interfaces: the Lean core engine and the native ABI

LiveHD has three ways to run a simulator, and each has an interface for "an engine":

- the Lean RTL routes, `Compiler.Engine σ` ([engine.md](../../pass/lean/tools/formats/engine.md));
- LIFT's ISA simulators, `LIFT.IsaEngine Ref σ` ([isa_engine.md](../../pass/ISA/formats/isa_engine.md));
- the native simulator behind `lhd sim`: a DUT object's `Native_state_image`
  ([`core/sim_native_abi.hpp`](../../core/sim_native_abi.hpp)), run by `Native_instance`
  ([`core/sim_native_rt.hpp`](../../core/sim_native_rt.hpp)), and the testbench's run-time ABI `Rt`
  ([`sim/runtime/tb_abi.hpp`](../runtime/tb_abi.hpp)).

The two Lean structures map into one core structure, `Sim.Engine_Core`
([`formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`](../../formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean)):
`Compiler.Engine.toEngineCore` and `LIFT.IsaEngine.toEngineCore`. Each keeps its own structure, its
names and its faster entry points; the core is how a lockstep harness or a theorem sees any Lean
engine, one step at a time. This page says what each core field is on each side, and what the
native interface has in its place, or that it has nothing.

This page is written from the code. When the two disagree, the code is right: fix this page.

## The core

```lean
-- formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean
structure Engine_Core (Start Input Output Halt View : Type) (σ : Type) where
  name      : String
  load      : Start → σ
  step      : Input → σ → Except (Halt × σ) (Output × σ)
  stepStats : Input → σ → Except (Halt × σ) (Output × σ) × Engine_Counters
  view      : σ → View
  logLine   : σ → σ → Option String
  save?     : Option (σ → ByteArray)
  restore?  : Option (ByteArray → Except String σ)
```

The contract, `Engine_Core.SoundWith E R Inv`, is stated once against a reference
(`Engine_Reference`: a start and a step on views): the loaded state stands for the reference's
start; a step taken from a state with `Inv` is the reference's step on the view; the counting step
is the step; a restored checkpoint stands for the saved state. `Engine_Core.Halts_As` adds that the
engine stops exactly where and why the reference does. What follows (runs, two engines agreeing) is
proved once in the same file. The native simulator has no contract: its agreement with the Lean
routes is tested, not proved (`sim_compare_test`, `lhd_ckpt_import_test`, `dcert_parity`).

## Field by field

| Core | RTL `Engine σ` | LIFT `IsaEngine Ref σ` | Native: `Native_state_image`, `Native_instance` | Native: `Rt` |
| --- | --- | --- | --- | --- |
| `σ`, the engine's state | the route's own (ir, ref: the runtime state; vc: tables and the last environment; fp: the residual's encoded state) | the engine's own (`fast`: words and pages) | a DUT instance's 64-bit state words (`<stem>.dut.json`'s `words`); under `lhd sim` they lie in the test's `state` from the instance's `base` (`drv.tb.json`'s `instances`); a standalone object: `Native_state_image.words` words of a `Native_instance`, allocated per instance, never global | the test's `state` argument and `frame` (its spilled locals) |
| `name` | `name`: the route (`ir`, `vc`, `ref`, `fp`) | `name`: the engine (`fast`, `arch`, the knob spellings) | none: an object is found by its exported descriptor symbol; `<stem>.dut.json` names the DUT | none |
| `Start`, `load` | `load s`: a runtime state (the power-on state `startState`, or `Ckpt.restore` of a checkpoint) | `load img tohost`: a program image and the exit device's address | `lhd sim`: `power_on` (every word zero, then registers' `init`, memory images, the rest drawn from the run's seed: [dut.md](dut.md#power-on)), then the settle kernels; a standalone object: `Native_objects::instantiate`, then `Native_instance::reset` (zero, then the object's sparse `initial` table, `initial_count` pairs of word and value) | a resumed run restores `frame`, `cycle`, `tick_index`, `period` and sets `resume`, `resume_stmt` |
| `Input` | a tick: `ClockEdges` and `RuntimeInput`, by input ordinal | `Unit`: an ISA step takes no input | none as an argument: a clock period starts by writing the input ports' words ([dut.md](dut.md#the-kernel-schedule)) | `unknown` draws the value of a `?` literal; `plusarg`, `integer_plusarg` read run-time arguments |
| `step` | `step e i q`: the outputs before the edge and the state after it, or a refusal with the state | `run s 1`: `fuel` means it stepped; `done`, `unsupported` are stops | one clock period: the `edge` kernels, `commit`, the `fall` kernels and `fall_commit`, the `settle` kernels ([dut.md](dut.md#the-kernel-schedule)); a standalone object: `Native_instance::step` runs the scheduled actions in order, skipping one whose dirty bits are clear | the test function steps its DUT instances in its tick loop |
| `Output` | `Array BV`, by output ordinal, before the edge | `Unit` | none as a result: the output ports' words, settled on the new state, after the edge | none |
| `Halt` | `String`: why the engine refused (a runtime check) | `Stop`: `done`, `unsupported` | none: a DUT step does not stop; an undefined access (a division by zero, an index past an array) sets the instance's flag words | `undefined` reports those flags and the run goes on; `stop` (trace object only) ends a replay before the next step; a test ends by returning its failed-assert count (`assert_fail` reports each) |
| `stepStats`, counters | no counters | `runStats s 1`: the steps on each path | none | `period` counts the DUT steps taken; `sim.eval_counts` (`eval_word`) counts kernel evaluations |
| `View`, `view` | `RuntimeState`: flops and memories by ordinal, named by `<top>_io.json` | `Ref`: the reference machine (RISC-V route 1: `RV32_Arch_Model`'s or `RV64_Arch_Model`'s machine and the driver's tick count) | the state words themselves, named by `<stem>.dut.json`'s fields ([dut.md](dut.md#where-a-value-lies)); a standalone object publishes its first `public_words` (`Native_instance::state`), the rest private, addressed by offsets inside the object | none |
| `logLine` | none (the `STEP` lines are the drivers', from the outputs) | `commitLine`: Spike's `--log-commits` line | none | `print` (a test's prints), `trace` (before and after stepping every DUT instance, for a replay's VCD) |
| `save?`, `restore?` | none: a checkpoint is `Ckpt.save` of `view` (`lhdcert-ckpt v1`, [ckpt.md](../../pass/lean/tools/formats/ckpt.md)), restored through `load` or `reload` | the engine's own bytes (none yet: `lift-ckpt v1` is planned for M6) | none in the image: `state.bin` is every state word | `checkpoint` is called once `ckpt_left` runs out and writes `state.bin`, `frame.bin`, `meta.json` ([ckpt.md](ckpt.md)); `resume`, `resume_stmt` restart from one |

The names connect the views: a flop's or memory's `sim` in `<top>_io.json` is the `name` of its
field in `<stem>.dut.json` (`graph/sim_names.hpp`), so `lhd_ckpt import-lhd` turns a native
`state.bin` into a Lean checkpoint, which `load` takes. The instants differ: `STEP` lines are
sampled before the edge, `TRACE` lines and both VCDs after it ([trace.md](trace.md)).

## What has no counterpart

- **RTL only.** `reload q s` (compaction keeps vc's environment) and `peek?` (a closed loop's
  outputs without the edge). The native testbench is a Pyrope program, not a closed loop over a
  host, so it has neither.
- **LIFT only.** `run s n`: the whole budget in one call, the engine's own fast loop; its contract
  (`IsaEngine.SoundWith.run`) is LIFT's. The native counterpart of a budget is the test's tick
  loop (`cycle`, `period`, `tick_index`). `AnyEngine` and `select`, which pick an engine by name.
- **Core only.** `Engine_Core.Halts_As` (exact stops): LIFT's engines have it; an RTL engine may
  refuse any step.
- **Native only.** `Native_state_image.abi` (`native_state_abi`, 1) and the layout rule's version
  (`native_layout_version`): a Lean structure's version is its source. The `Rt` services a
  testbench needs (`assert_fail`, `str`, `unknown`, the plusargs, `resolved_params`, `user`): the
  Lean drivers take stimulus, bind and edge files and options instead
  ([README.md](README.md#lean-simulators)).

## Lockstep

One Lean harness runs two engines side by side and reports the first step where they part
(`Sim.lockstepLoop`, `Sim.lockstepCompare`:
[`formal/lean/LeanSemanticPrimitives/Sim/Engine_Lockstep.lean`](../../formal/lean/LeanSemanticPrimitives/Sim/Engine_Lockstep.lean)).
Its instances: LIFT route 1's `EngineLockstep` (any two ISA engines; `Fast_Engine/Lockstep` is
`fast` against `arch`), the Sail oracle's `lift_lockstep` (Sail's model against `RV32_Arch_Model`), and
`cert_run lockstep:<route>`. `Sim.Engine_Core.step_agree` proves what it checks: two engines with
the contract and exact stops take the same step from states that view the same.

The native simulator has no lockstep. A native and a Lean run are compared after the fact, cycle by
cycle: `pass/lean/tools/scripts/sim_compare.py diff` ([trace.md](trace.md#comparing-a-native-and-a-lean-run)).
