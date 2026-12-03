# LIFT's ISA-independent modules (prefix `LIFT`)

What every ISA's simulators share. Nothing here knows about RISC-V.

## What is here

| module | what |
|---|---|
| `LIFT/Mem.lean` | byte-addressed memory as the reference models see it |
| `LIFT/Engine.lean` | the engine interface, `IsaEngine`: one interface for an ISA's simulators, its contract, the selector |
| `LIFT/Audit.lean` | the axiom gate lines of this prefix's theorems |

- `LIFT.Mem` is a function from a byte address (`Nat`) to a byte (`BitVec 8`).
- `Mem.write m a b` writes one byte.
- `Mem.write_same`: reading the written address gives the written byte.
- `Mem.write_other`: reading any other address gives the old byte.

Every memory proof starts from these two lemmas. A fast simulator keeps memory differently
(`ByteArray` pages) and is related to `LIFT.Mem` by a view function.

## The engine interface (`LIFT/Engine.lean`)

An ISA has several simulators: a reference model, a fast interpreter, later others. Each is an
engine, `IsaEngine Ref σ`, with its own state `σ` and a view to the ISA's reference state `Ref`.
The format, the theorems and how to add an engine: `../formats/isa_engine.md`.

- **Fields:** `name`; `load` (a program image and the exit device's address); `run s n` (the state,
  why it stopped: `Stop.done`, `unsupported` or `fuel`, and the steps left); `runStats` (the same run
  with the engine's counters); `view`; `commitLine`; `save?` and `restore?` (checkpoints, optional).
- **The reference** `IsaRef`: a start state, a step and an end test; its loop is `runByStep`.
- **The contract** `IsaEngine.SoundWith E R Inv`: the loaded state stands for the reference's start;
  from a state with `Inv`, `run s n` keeps `Inv` and is `n` steps of the reference's loop on the
  view; the counting run is the run; a restored checkpoint stands for the saved state.
- **Theorems** (kernel-only, gated in `Audit.lean`): `runByStep_view` (a run of a step that commutes
  with `view` is the reference's run), `IsaEngine.ofStep_sound` (an engine made of a step has the
  contract), `SoundWith.run_load`, `SoundWith.agree` (two engines with the contract, loaded from
  the same image, run to the same state), `select_mem`.
- **The kit:** `IsaEngine.ofStep` (an engine from a step), `IsaEngine.logRun` (the commit log on
  any engine), `select` (an engine by name).

What follows from the contract is proved once per ISA, not per engine. RISC-V route 1: every engine
with the contract equals Sail's model on ClassI runs (`LIFTRVSail.Bridge.engine_eq_sail_on_classI`).

## Next

| item | for |
|---|---|
| events: a bus request, a commit | the traces both routes emit, compared with the RTL's |
| memory as `ByteArray` pages, with a view to `LIFT.Mem` and its lemmas | every `Fast` simulator |
| program loading on top of `HDLProof.Run.Image` (ELF, `.bin`, `.hex`) | every driver |
| checkpoints (`lift-ckpt v1`, behind the engine's `save?` and `restore?`) | every driver |
| trace and commit-log formats | differential runs against Spike and Sail's C emulator |

Each comes when the first route needs it (milestone M2 or later).
