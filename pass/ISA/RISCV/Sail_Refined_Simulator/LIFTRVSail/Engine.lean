/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: the RISC-V engines (`IsaEngine`) and how to choose one

Route 1's simulators as LIFT engines (`LIFT/Engine.lean`, `pass/ISA/formats/isa_engine.md`):
- the reference state `RefState` is `Arch`'s machine and the driver's count of steps since the last
  clock tick, what `Fast.view` gives;
- the reference `archRef` is `Arch`'s driver loop: the start of `lift_oracle` (`Arch.init` on the
  image's bytes), `Arch.driverStep` (Sail's `try_step`, then `tick_clock` every second step), and
  the end when HTIF reports it;
- `fastEngine` is the simulator `Fast`, unchanged: its run is `Fast.run`, the tail-recursive loop;
  its counters are the steps on the fast path and on the slow path; its commit line is
  `Fast.commitLine`;
- `archEngine` is `Arch` itself, run by `runByStep` on `Arch.driverStep`: the reference, and slow.
  Its state is the reference state. After each step it reads the 32 registers into an array
  (`compactX`), so a register read never walks back through every earlier write; `compactX a = a`
  (`EngineSound.lean`). Memory stays `Arch`'s function of writes, so a read walks back through the
  stores: a run of millions of stores is slow. Its one counter, `arch`, counts the steps.
- `genEngine` (milestone G3) runs `Fast`'s state with a step made of `Fast`'s guards and decoder, then
  the functions `isem_gen` generated from the `ISem` terms (`Gen/Step.lean`), else `Fast`'s slow path;
  its loop, load, view and commit line are built as `fast`'s; its counters are the steps on the
  generated functions (`gen`) and on the slow path (`slow`).
- `cacheEngine` (milestone M5b) runs `Fast`'s state with `Fast`'s guards, arms and slow path and a
  decode cache (`Cache/Step.lean`): a step runs the instruction recorded for its pc, or fetches and
  decodes it as `Fast` does and records it; a store drops the entry of the word it writes, a slow step
  drops the whole cache; HTIF's `done` is tested only after a slow step. Its load, view and commit
  line are `fast`'s; its counters are the steps on the fast path (`cache`) and on the slow path
  (`slow`).
- `blockEngine` (milestone M5c) runs `Fast`'s state with `cache`'s decode cache and step, and basic
  blocks over the cache (`Block/Step.lean`): runs of cached instructions with the guards, the
  interrupt test, the fuel test and the counter updates done once per run of blocks (an interrupt
  budget from `mtime` and `mtimecmp`), then one step of `cache`. Its load, view and commit line are
  `fast`'s; its counters are the steps on the fast path, in blocks or by `cache`'s step (`block`), and on
  the slow path (`slow`).

The engines' commit lines are `Fast.commitLineOf` on the state before the step, so their logs are
the same text for the same run.

`selectEngine name` picks one by name (`lift_run engine:<name>`); `defaultEngine` is `fast`.

The contract of each engine, the M2.3 form `view (run s n) = Fast.archRunN n (view s)`, and the
selector's: `EngineSound.lean`. What the contract gives on Sail's model:
`Bridge/FastSail.lean`, `engine_eq_sail_on_classI`.
-/
import LIFT.Engine
import LIFTRVSail.Fast.Log
import LIFTRVSail.Gen.Step
import LIFTRVSail.Cache.Step
import LIFTRVSail.Block.Step

namespace LIFTRVSail

open LIFT LIFTRV

/-- The reference state of route 1's engines: `Arch`'s machine, and the driver's count of steps
since the last clock tick (0 or 1). -/
abbrev RefState := Arch.Machine × Nat

/-- The start of a program image as `Fast.load` makes it, seen as `Arch`'s state: `Arch.init` at
the image's entry, HTIF at `tohost`, memory the image's bytes below 2^32 (0 elsewhere). -/
def archStart (img : HDLProof.Run.Image) (tohost : Option Nat) : RefState :=
  (Arch.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec))
    (Fast.viewMem (Fast.pagesOf img)), 0)

/-- **Route 1's reference: `Arch`'s driver loop.** -/
def archRef : IsaRef RefState where
  start := archStart
  step s := Arch.driverStep s.1 s.2
  done s := s.1.htif.done

/-- A RISC-V engine of route 1: an engine over `RefState`. -/
abbrev Engine := IsaEngine RefState

/-! ## `fast`: the simulator `Fast` -/

/-- `Fast`, unchanged: `Fast.load`, the run loop `Fast.run`, the counting loop `Fast.runStats`,
`Fast.view`, `Fast.commitLine`. -/
def fastEngine : Engine Fast.M where
  name := "fast"
  load := Fast.load
  run m n := Fast.run m n
  runStats m n :=
    match Fast.runStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("fast", n - left - slow), ("slow", slow)])
  view := Fast.view
  commitLine := Fast.commitLine

/-! ## `arch`: `Arch` itself -/

/-- The same machine with its 32 registers read once into an array: a register read is then one
array access, not a walk back through every earlier write. -/
def compactX (a : Arch.Machine) : Arch.Machine :=
  let arr : Array (BitVec 32) := Array.ofFn (n := 32) fun j => a.x j
  { a with x := fun j => arr[j.val]'(by simp [arr, j.isLt]) }

/-- `Arch`'s driver step, with the registers compacted after it. -/
def archStep (s : RefState) : Option RefState :=
  (Arch.driverStep s.1 s.2).map fun p => (compactX p.1, p.2)

/-- The commit line of a step of `Arch`: `Fast.commitLineOf` on the state before it, with the
registers after it. -/
def archCommitLine (s s' : RefState) : Option String :=
  Fast.commitLineOf s.1 fun r => UInt32.ofBitVec (s'.1.x ⟨r % 32, Nat.mod_lt _ (by decide)⟩)

/-- `Arch` as an engine: its state is the reference state, its run `runByStep` on `archStep`. -/
def archEngine : Engine RefState :=
  IsaEngine.ofStep "arch" archStart archStep (fun s => s.1.htif.done) id archCommitLine

/-! ## `gen`: `Fast`'s decoder and the functions generated from the `ISem` terms (milestone G3) -/

/-- `gen`: `Fast.load`, the run loop `Gen.genRun` (`Fast.loop` with `Gen.genStepF`), the counting loop
`Gen.genRunStats`, `Fast.view`, `Fast.commitLine`. -/
def genEngine : Engine Fast.M where
  name := "gen"
  load := Fast.load
  run m n := Gen.genRun m n
  runStats m n :=
    match Gen.genRunStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("gen", n - left - slow), ("slow", slow)])
  view := Fast.view
  commitLine := Fast.commitLine

/-! ## `cache`: `Fast` with a decode cache (milestone M5b) -/

/-- `cache`: `Fast.load`, the run loop `Cache.run` (`Fast`'s step with a decode cache, HTIF's `done`
tested only after a slow step), the counting loop `Cache.runStats`, `Fast.view`, `Fast.commitLine`. -/
def cacheEngine : Engine Fast.M where
  name := "cache"
  load := Fast.load
  run m n := Cache.run m n
  runStats m n :=
    match Cache.runStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("cache", n - left - slow), ("slow", slow)])
  view := Fast.view
  commitLine := Fast.commitLine

/-! ## `block`: basic blocks over `cache`'s decode cache (milestone M5c) -/

/-- `block`: `Fast.load`, the run loop `Block.run` (runs of blocks over `cache`'s decode cache, then
`cache`'s step), the counting loop `Block.runStats`, `Fast.view`, `Fast.commitLine`. -/
def blockEngine : Engine Fast.M where
  name := "block"
  load := Fast.load
  run m n := Block.run m n
  runStats m n :=
    match Block.runStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("block", n - left - slow), ("slow", slow)])
  view := Fast.view
  commitLine := Fast.commitLine

/-! ## Choosing one -/

/-- The engines `lift_run` can run, by name. -/
def engines : List (AnyEngine RefState) :=
  [⟨_, fastEngine⟩, ⟨_, archEngine⟩, ⟨_, genEngine⟩, ⟨_, cacheEngine⟩, ⟨_, blockEngine⟩]

/-- The engine `lift_run` runs when none is named. -/
def defaultEngine : String := "fast"

/-- The engine called `name`, or a message naming the engines there are. -/
def selectEngine (name : String) : Except String (AnyEngine RefState) := select engines name

end LIFTRVSail
