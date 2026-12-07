/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: the RISC-V engines (`IsaEngine`) and how to choose one

Route 1's simulators as LIFT engines (`LIFT/Engine.lean`, `pass/ISA/formats/isa_engine.md`):
- the reference state `RefState` is `Arch_Model`'s machine and the driver's count of steps since the last
  clock tick, what `Fast_Engine.view` gives;
- the reference `archRef` is `Arch_Model`'s driver loop: the start of `lift_oracle` (`Arch_Model.init` on the
  image's bytes), `Arch_Model.driverStep` (Sail's `try_step`, then `tick_clock` every second step), and
  the end when HTIF reports it;
- `fastEngine` is the simulator `Fast_Engine`, unchanged: its run is `Fast_Engine.run`, the tail-recursive loop;
  its counters are the steps on the fast path and on the slow path; its commit line is
  `Fast_Engine.commitLine`;
- `archEngine` is `Arch_Model` itself, run by `runByStep` on `Arch_Model.driverStep`: the reference, and slow.
  Its state is the reference state. After each step it reads the 32 registers into an array
  (`compactX`), so a register read never walks back through every earlier write; `compactX a = a`
  (`EngineSound.lean`). Memory stays `Arch_Model`'s function of writes, so a read walks back through the
  stores: a run of millions of stores is slow. Its one counter, `arch`, counts the steps.
- `generatedEngine` (milestone G3) runs `Fast_Engine`'s state with a step made of `Fast_Engine`'s guards and decoder, then
  the functions `isem_gen` generated from the `ISem` terms (`Generated_Engine/Step.lean`), else `Fast_Engine`'s slow path;
  its loop, load, view and commit line are built as `fast`'s; its counters are the steps on the
  generated functions (`generated`) and on the slow path (`slow`).
- `cachedEngine` (milestone M5b; since G4 `cacheDispatchEngine .hand`, the cache dispatch `Cache_Dispatch` over
  the hand-written arms; `generatedCacheEngine` is the same dispatch over the generated arms) runs `Fast_Engine`'s
  state with `Fast_Engine`'s guards, arms and slow path and a decode cache (`Cache_Dispatch/Step.lean`): a step runs the instruction recorded for its pc, or fetches and
  decodes it as `Fast_Engine` does and records it; a store drops the entry of the word it writes, a slow step
  drops the whole cache; HTIF's `done` is tested only after a slow step. Its load, view and commit
  line are `fast`'s; its counters are the steps on the fast path (`cached`) and on the slow path
  (`slow`).
- `blockEngine` (milestone M5c; since G4 `blockDispatchEngine .hand`, the block dispatch `Block_Dispatch` over the
  hand-written arms; `generatedBlockEngine` is the same dispatch over the generated arms) runs `Fast_Engine`'s
  state with the cache dispatch's decode cache and step, and basic blocks over the cache
  (`Block_Dispatch/Step.lean`): runs of cached instructions with the guards, the
  interrupt test, the fuel test and the counter updates done once per run of blocks (an interrupt
  budget from `mtime` and `mtimecmp`), then one step of `cached`. Its load, view and commit line are
  `fast`'s; its counters are the steps on the fast path, in blocks or by `cached`'s step (`block`), and on
  the slow path (`slow`).

The engines' commit lines are `Fast_Engine.commitLineOf` on the state before the step, so their logs are
the same text for the same run.

`selectEngine name` picks one by name (`lift_run engine:<name>`); `defaultEngine` is `fast`. The words
`gen` and `cache`, the names of `generated` and `cached` before they were renamed, are deprecated
aliases (`engineAliases`): `selectEngine` takes them, `engines` does not list them, and they are to
be removed with G4's knob engine (`pass/ISA/formats/isa_engine.md`).

The contract of each engine, the M2.3 form `view (run s n) = Fast_Engine.archRunN n (view s)`, and the
selector's: `EngineSound.lean`. What the contract gives on Sail's model:
`Sail_Bridge/FastSail.lean`, `engine_eq_sail_on_classI`.
-/
import LIFT.Engine
import LIFTRVSail.Fast_Engine.Log
import LIFTRVSail.Generated_Engine.Step
import LIFTRVSail.Cached_Engine.Step
import LIFTRVSail.Cache_Dispatch.Step
import LIFTRVSail.Block_Dispatch.Step
import LIFTRVSail.Block_Engine.Step

namespace LIFTRVSail

open LIFT LIFTRV

/-- The reference state of route 1's engines: `Arch_Model`'s machine, and the driver's count of steps
since the last clock tick (0 or 1). -/
abbrev RefState := Arch_Model.Machine × Nat

/-- The start of a program image as `Fast_Engine.load` makes it, seen as `Arch_Model`'s state: `Arch_Model.init` at
the image's entry, HTIF at `tohost`, memory the image's bytes below 2^32 (0 elsewhere). -/
def archStart (img : HDLProof.Run.Image) (tohost : Option Nat) : RefState :=
  (Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec))
    (Fast_Engine.viewMem (Fast_Engine.pagesOf img)), 0)

/-- **Route 1's reference: `Arch_Model`'s driver loop.** -/
def archRef : IsaRef RefState where
  start := archStart
  step s := Arch_Model.driverStep s.1 s.2
  done s := s.1.htif.done

/-- A RISC-V engine of route 1: an engine over `RefState`. -/
abbrev Engine := IsaEngine RefState

/-! ## `fast`: the simulator `Fast_Engine` -/

/-- `Fast_Engine`, unchanged: `Fast_Engine.load`, the run loop `Fast_Engine.run`, the counting loop `Fast_Engine.runStats`,
`Fast_Engine.view`, `Fast_Engine.commitLine`. -/
def fastEngine : Engine Fast_Engine.M where
  name := "fast"
  load := Fast_Engine.load
  run m n := Fast_Engine.run m n
  runStats m n :=
    match Fast_Engine.runStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("fast", n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-! ## `arch`: `Arch_Model` itself -/

/-- The same machine with its 32 registers read once into an array: a register read is then one
array access, not a walk back through every earlier write. -/
def compactX (a : Arch_Model.Machine) : Arch_Model.Machine :=
  let arr : Array (BitVec 32) := Array.ofFn (n := 32) fun j => a.x j
  { a with x := fun j => arr[j.val]'(by simp [arr, j.isLt]) }

/-- `Arch_Model`'s driver step, with the registers compacted after it. -/
def archStep (s : RefState) : Option RefState :=
  (Arch_Model.driverStep s.1 s.2).map fun p => (compactX p.1, p.2)

/-- The commit line of a step of `Arch_Model`: `Fast_Engine.commitLineOf` on the state before it, with the
registers after it. -/
def archCommitLine (s s' : RefState) : Option String :=
  Fast_Engine.commitLineOf s.1 fun r => UInt32.ofBitVec (s'.1.x ⟨r % 32, Nat.mod_lt _ (by decide)⟩)

/-- `Arch_Model` as an engine: its state is the reference state, its run `runByStep` on `archStep`. -/
def archEngine : Engine RefState :=
  IsaEngine.ofStep "arch" archStart archStep (fun s => s.1.htif.done) id archCommitLine

/-! ## `generated`: `Fast_Engine`'s decoder and the functions generated from the `ISem` terms (milestone G3) -/

/-- `generated`: `Fast_Engine.load`, the run loop `Generated_Engine.genRun` (`Fast_Engine.loop` with `Generated_Engine.genStepF`), the counting loop
`Generated_Engine.genRunStats`, `Fast_Engine.view`, `Fast_Engine.commitLine`. -/
def generatedEngine : Engine Fast_Engine.M where
  name := "generated"
  load := Fast_Engine.load
  run m n := Generated_Engine.genRun m n
  runStats m n :=
    match Generated_Engine.genRunStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("generated", n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-! ## The cache dispatch (milestone M5b; any instruction code since G4) -/

/-- The cache dispatch (`Cache_Dispatch`) over the instruction code `code`, called `name`: `Fast_Engine.load`, the
run loop `Cache_Dispatch.run code` (the code's step with a decode cache, HTIF's `done` tested only after a
slow step), the counting loop `Cache_Dispatch.runStats code`, `Fast_Engine.view`, `Fast_Engine.commitLine`; its
counters are the steps on the fast path (named `name`) and on the slow path (`slow`). `@[inline]`, so the
loop of each engine below is compiled for its literal code. -/
@[inline] def cacheDispatchEngine (code : Instruction_Code.CodeKnob) (name : String) : Engine Fast_Engine.M where
  name := name
  load := Fast_Engine.load
  run m n := Cache_Dispatch.run code m n
  runStats m n :=
    match Cache_Dispatch.runStats code m n with
    | (m', st, left, slow) => ((m', st, left), #[(name, n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-- `cached` (milestone M5b): the cache dispatch over the hand-written arms (`Fast_Engine`'s). -/
def cachedEngine : Engine Fast_Engine.M := cacheDispatchEngine .hand "cached"

/-- `generated+cache` (G4): the cache dispatch over the generated arms (G3's). -/
def generatedCacheEngine : Engine Fast_Engine.M := cacheDispatchEngine .generated "generated+cache"

/-! ## The block dispatch (milestone M5c; any instruction code since G4) -/

/-- The block dispatch (`Block_Dispatch`) over the instruction code `code`, called `name`: `Fast_Engine.load`, the
run loop `Block_Dispatch.run code` (runs of basic blocks over the cache dispatch's decode cache, then the
cache dispatch's step), the counting loop `Block_Dispatch.runStats code`, `Fast_Engine.view`,
`Fast_Engine.commitLine`; its counters are the steps on the fast path, in blocks or by the cache dispatch's
step (named `name`), and on the slow path (`slow`). `@[inline]`, so the loop of each engine below is
compiled for its literal code. -/
@[inline] def blockDispatchEngine (code : Instruction_Code.CodeKnob) (name : String) : Engine Fast_Engine.M where
  name := name
  load := Fast_Engine.load
  run m n := Block_Dispatch.run code m n
  runStats m n :=
    match Block_Dispatch.runStats code m n with
    | (m', st, left, slow) => ((m', st, left), #[(name, n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-- `block` (milestone M5c): the block dispatch over the hand-written arms (`Fast_Engine`'s). -/
def blockEngine : Engine Fast_Engine.M := blockDispatchEngine .hand "block"

/-- `generated+block` (G4): the block dispatch over the generated arms (G3's). -/
def generatedBlockEngine : Engine Fast_Engine.M := blockDispatchEngine .generated "generated+block"

/-! ## Choosing one -/

/-- The engines `lift_run` can run, by name. -/
def engines : List (AnyEngine RefState) :=
  [⟨_, fastEngine⟩, ⟨_, archEngine⟩, ⟨_, generatedEngine⟩, ⟨_, cachedEngine⟩, ⟨_, blockEngine⟩,
    ⟨_, generatedCacheEngine⟩, ⟨_, generatedBlockEngine⟩]

/-- The engine `lift_run` runs when none is named. -/
def defaultEngine : String := "fast"

/-- The deprecated engine names, each with the name of the engine it stands for: `gen` and `cache` were
the names of `generated` and `cached`. `selectEngine` takes them; `engines` does not list them. To be
removed with G4's knob engine (`pass/ISA/formats/isa_engine.md`). -/
def engineAliases : List (String × String) := [("gen", "generated"), ("cache", "cached")]

/-- The engine called `name` (a deprecated alias, `engineAliases`, stands for its engine's name), or a
message naming the engines there are. -/
def selectEngine (name : String) : Except String (AnyEngine RefState) :=
  select engines ((List.lookup name engineAliases).getD name)

end LIFTRVSail
