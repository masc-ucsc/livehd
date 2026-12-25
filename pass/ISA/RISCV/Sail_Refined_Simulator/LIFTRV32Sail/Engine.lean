/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: the RISC-V engines (`IsaEngine`) and how to choose one

Route 1's simulators as LIFT engines (`LIFT/Engine.lean`, `pass/ISA/formats/isa_engine.md`):
- the reference state `RefState` is `RV32_Arch_Model`'s machine and the driver's count of steps since the last
  clock tick, what `Fast_Engine.view` gives;
- the reference `archRef` is `RV32_Arch_Model`'s driver loop: the start of `lift_oracle` (`RV32_Arch_Model.init` on the
  image's bytes), `RV32_Arch_Model.driverStep` (Sail's `try_step`, then `tick_clock` every second step), and
  the end when HTIF reports it;
- `fastEngine` is the simulator `Fast_Engine`, unchanged: its run is `Fast_Engine.run`, the tail-recursive loop;
  its counters are the steps on the fast path and on the slow path; its commit line is
  `Fast_Engine.commitLine`;
- `archEngine` is `RV32_Arch_Model` itself, run by `runByStep` on `RV32_Arch_Model.driverStep` (`IsaEngine.ofStep`): the
  reference, and slow. Both of `RV32_Arch_Model`'s function-valued parts are kept compact, so a step takes the same time
  however long the run (before, a run of `n` steps took time quadratic in `n`):
  - the registers: after each step it reads the 32 registers into an array (`compactX`), so a register read never
    walks back through every earlier write; `compactX a = a` (`EngineSound.lean`);
  - the memory: its state (`ArchState`) is a page table of the bytes written so far (`Arch_Engine.Pages`, 4 KiB
    pages in a hash map), a machine whose memory is the program image (`archStart`'s, built once when the engine
    loads), and the tick count. The machine it steps reads the table first and the image below it
    (`Arch_Engine.overlay`, the view `archView`); after each step, the bytes of the step's store go into the table
    (`Arch_Engine.fold`), so a read never walks back through more than one step's writes. The step is
    `Arch_Engine.driverStepFP`, the driver step that also gives the bytes of the store of the instruction it
    decoded, so the instruction is fetched and decoded once a step. The view is the reference state with no
    invariant: `driverStepFP`'s step is the driver step (`Arch_Engine.driverStepFP_fst`), and the fold keeps the
    memory for every table and every step (`Arch_Engine.fold_mem`, from the step's frame).
  Its one counter, `arch`, counts the steps.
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

The six knob engines share `Fast_Engine`'s state `M`, so they share its checkpoints (`lift-ckpt v1`, milestone
M6, `Fast_Engine/Ckpt.lean`): `save?` and `restore?` are `Fast_Engine.Ckpt.save` and `restore`, and a checkpoint
saved by one resumes on any other. `arch` has none: its image is a function.

`selectEngine name` picks one by name (`lift_run engine:<name>`): the engines are composed of two knobs
(`Engine_Knobs.lean`), the instruction code (`fast`: the hand-written arms; `generated`) and the dispatch
(`step`, `cache`, `block`), spelled with `+` (`engine:generated+cache`); `knobEngine` maps the knobs to the six
engines above, and `arch` is the reference. `defaultEngine` is `fast`. The canonical names are the knobs'
spellings: `cachedEngine` is called `fast+cache` and `blockEngine` `fast+block`. `cache` and `block` are knob
spellings (the default code with that dispatch). The old words `gen` and `cached` (deprecated aliases from the
explicit names until the census used the canonical names) are gone: they are unknown engines now.

The contract of each engine, the M2.3 form `view (run s n) = Fast_Engine.archRunN n (view s)`, and the
selector's: `EngineSound.lean`. What the contract gives on Sail's model:
`Sail_Bridge/FastSail.lean`, `engine_eq_sail_on_classI`.
-/
import LIFT.Engine
import LIFTRV32Sail.Fast_Engine.Log
import LIFTRV32Sail.Generated_Engine.Step
import LIFTRV32Sail.Cached_Engine.Step
import LIFTRV32Sail.Cache_Dispatch.Step
import LIFTRV32Sail.Block_Dispatch.Step
import LIFTRV32Sail.Engine_Knobs
import LIFTRV32Sail.Block_Engine.Step
import LIFTRV32Sail.Fast_Engine.Ckpt
import LIFTRV32Sail.Profile_Fold
import LIFTRV32Sail.Arch_Engine.Pages

namespace LIFTRV32Sail

open LIFT LIFTRV

/-- The reference state of route 1's engines: `RV32_Arch_Model`'s machine, and the driver's count of steps
since the last clock tick (0 or 1). -/
abbrev RefState := RV32_Arch_Model.Machine × Nat

/-- The start of a program image as `Fast_Engine.load` makes it, seen as `RV32_Arch_Model`'s state: `RV32_Arch_Model.init` at
the image's entry, HTIF at `tohost`, memory the image's bytes below 2^32 (0 elsewhere). -/
def archStart (img : HDLProof.Run.Image) (tohost : Option Nat) : RefState :=
  (RV32_Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec))
    (Fast_Engine.viewMem (Fast_Engine.pagesOf img)), 0)

/-- **Route 1's reference: `RV32_Arch_Model`'s driver loop.** -/
def archRef : IsaRef RefState where
  start := archStart
  step s := RV32_Arch_Model.driverStep s.1 s.2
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
  save? := some Fast_Engine.Ckpt.save
  restore? := some Fast_Engine.Ckpt.restore

/-! ## `arch`: `RV32_Arch_Model` itself -/

/-- The same machine with its 32 registers read once into an array: a register read is then one
array access, not a walk back through every earlier write. -/
def compactX (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  let arr : Array (BitVec 32) := Array.ofFn (n := 32) fun j => a.x j
  { a with x := fun j => arr[j.val]'(by simp [arr, j.isLt]) }

/-- The state of `arch`: the page table of the bytes written so far, `RV32_Arch_Model`'s machine whose memory is the
program image (the bytes before any store: the table holds every byte written since), and the driver's tick
count. -/
structure ArchState where
  pages : Arch_Engine.Pages
  m     : RV32_Arch_Model.Machine
  cnt   : Nat

/-- The reference state an `arch` state stands for: its machine reading the page table first and the image below
it (`Arch_Engine.overlay`), and the tick count. -/
def archView (s : ArchState) : RefState :=
  ({ s.m with mem := Arch_Engine.overlay s.pages s.m.mem }, s.cnt)

/-- The start of `arch`: the reference's start (`archStart`: its memory reads the image's pages, built once here)
and no byte written. -/
def archLoad (img : HDLProof.Run.Image) (tohost : Option Nat) : ArchState :=
  let s := archStart img tohost
  ⟨{}, s.1, s.2⟩

/-- One step of `arch`: `RV32_Arch_Model`'s driver step on the view (`Arch_Engine.driverStepFP`, which also gives the
bytes of the store of the instruction it decoded), those bytes into the page table (`Arch_Engine.fold`), and the
registers compacted. The machine kept keeps the image as its memory. -/
def archStep (s : ArchState) : Option ArchState :=
  let a := (archView s).1
  match Arch_Engine.driverStepFP a s.cnt with
  | (none, _) => none
  | (some (a', n'), fp) => some ⟨Arch_Engine.fold s.pages s.m.mem fp a', { compactX a' with mem := s.m.mem }, n'⟩

/-- The commit line of a step of `RV32_Arch_Model`: `Fast_Engine.commitLineOf` on the view before it, with the
registers after it. -/
def archCommitLine (s s' : ArchState) : Option String :=
  Fast_Engine.commitLineOf (archView s).1 fun r => UInt32.ofBitVec (s'.m.x ⟨r % 32, Nat.mod_lt _ (by decide)⟩)

/-- `RV32_Arch_Model` as an engine: its run is `runByStep` on `archStep`, its view `archView`. -/
def archEngine : Engine ArchState :=
  IsaEngine.ofStep "arch" archLoad archStep (fun s => s.m.htif.done) archView archCommitLine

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
  save? := some Fast_Engine.Ckpt.save
  restore? := some Fast_Engine.Ckpt.restore

/-! ## The cache dispatch (milestone M5b; any instruction code since G4) -/

/-- The cache dispatch (`Cache_Dispatch`) over the instruction code `code`, called by its knobs
(`<code>+cache`): `Fast_Engine.load`, the
run loop `Cache_Dispatch.run code` (the code's step with a decode cache, HTIF's `done` tested only after a
slow step), the counting loop `Cache_Dispatch.runStats code`, `Fast_Engine.view`, `Fast_Engine.commitLine`; its
counters are the steps on the fast path (named as the engine) and on the slow path (`slow`). `@[inline]`, so the
loop of each engine below is compiled for its literal code. -/
@[inline] def cacheDispatchEngine (code : Instruction_Code.CodeKnob) : Engine Fast_Engine.M where
  name := Knobs.name ⟨code, .cache⟩
  load := Fast_Engine.load
  run m n := Cache_Dispatch.run code m n
  runStats m n :=
    match Cache_Dispatch.runStats code m n with
    | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .cache⟩, n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine
  save? := some Fast_Engine.Ckpt.save
  restore? := some Fast_Engine.Ckpt.restore

/-- `fast+cache` (milestone M5b's `cached`): the cache dispatch over the hand-written arms (`Fast_Engine`'s). -/
def cachedEngine : Engine Fast_Engine.M := cacheDispatchEngine .hand

/-- `generated+cache` (G4): the cache dispatch over the generated arms (G3's). -/
def generatedCacheEngine : Engine Fast_Engine.M := cacheDispatchEngine .generated

/-! ## The block dispatch (milestone M5c; any instruction code since G4) -/

/-- The block dispatch (`Block_Dispatch`) over the instruction code `code`, called by its knobs
(`<code>+block`): `Fast_Engine.load`, the
run loop `Block_Dispatch.run code` (runs of basic blocks over the cache dispatch's decode cache, then the
cache dispatch's step), the counting loop `Block_Dispatch.runStats code`, `Fast_Engine.view`,
`Fast_Engine.commitLine`; its counters are the steps on the fast path, in blocks or by the cache dispatch's
step (named as the engine), and on the slow path (`slow`). `@[inline]`, so the loop of each engine below is
compiled for its literal code. -/
@[inline] def blockDispatchEngine (code : Instruction_Code.CodeKnob) : Engine Fast_Engine.M where
  name := Knobs.name ⟨code, .block⟩
  load := Fast_Engine.load
  run m n := Block_Dispatch.run code m n
  runStats m n :=
    match Block_Dispatch.runStats code m n with
    | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .block⟩, n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine
  save? := some Fast_Engine.Ckpt.save
  restore? := some Fast_Engine.Ckpt.restore

/-- `fast+block` (milestone M5c's `block`): the block dispatch over the hand-written arms (`Fast_Engine`'s). -/
def blockEngine : Engine Fast_Engine.M := blockDispatchEngine .hand

/-- `generated+block` (G4): the block dispatch over the generated arms (G3's). -/
def generatedBlockEngine : Engine Fast_Engine.M := blockDispatchEngine .generated

/-! ## Choosing one: the knobs -/

/-- **The engine composed by the knobs** (`Engine_Knobs.lean`): the instruction code (`fast`, the hand-written
arms; `generated`) and the dispatch (`step`, `cache`, `block`). Each branch names its code as a literal, so
each engine's loop is compiled for that code alone (the dispatches are `@[specialize code]`). The step
dispatch's engines are `fast` and `generated` themselves, whose loops are the step dispatch's
(`Step_Dispatch.loop_hand`, `Step_Dispatch.loop_generated`). -/
def knobEngine : Knobs → Engine Fast_Engine.M
  | ⟨.hand, .step⟩ => fastEngine
  | ⟨.generated, .step⟩ => generatedEngine
  | ⟨.hand, .cache⟩ => cachedEngine
  | ⟨.generated, .cache⟩ => generatedCacheEngine
  | ⟨.hand, .block⟩ => blockEngine
  | ⟨.generated, .block⟩ => generatedBlockEngine

/-- Each knob engine is called by its knobs' canonical spelling. -/
theorem knobEngine_name : ∀ kn : Knobs, (knobEngine kn).name = kn.name
  | ⟨.hand, .step⟩ | ⟨.generated, .step⟩ | ⟨.hand, .cache⟩ | ⟨.generated, .cache⟩ | ⟨.hand, .block⟩
  | ⟨.generated, .block⟩ => rfl

/-- The engines `lift_run` can run, by their canonical names: the six knob engines and `arch`. -/
def engines : List (AnyEngine RefState) :=
  [⟨_, knobEngine ⟨.hand, .step⟩⟩, ⟨_, archEngine⟩, ⟨_, knobEngine ⟨.generated, .step⟩⟩,
    ⟨_, knobEngine ⟨.hand, .cache⟩⟩, ⟨_, knobEngine ⟨.generated, .cache⟩⟩, ⟨_, knobEngine ⟨.hand, .block⟩⟩,
    ⟨_, knobEngine ⟨.generated, .block⟩⟩]

/-- The engine `lift_run` runs when none is named. -/
def defaultEngine : String := "fast"

/-- The canonical name `lift_run engine:<name>` stands for: a knob spelling (`Knobs.parse`) stands for its
knobs' canonical spelling; any other name stands for itself (`arch`, or a name no engine has). The
old words `cache` and `block` are knob spellings (the knob word on the default code). -/
def canonicalEngineName (name : String) : String :=
  match Knobs.parse name with
  | some kn => kn.name
  | none => name

/-- The engine `lift_run engine:<name>` selects, or a message naming the engines there are. -/
def selectEngine (name : String) : Except String (AnyEngine RefState) :=
  select engines (canonicalEngineName name)

#guard canonicalEngineName "cache" = "fast+cache"
#guard canonicalEngineName "block" = "fast+block"
#guard canonicalEngineName "cached" = "cached"
#guard canonicalEngineName "gen" = "gen"
#guard (selectEngine "cached").toOption.isNone
#guard (selectEngine "gen").toOption.isNone
#guard (selectEngine "cache").toOption.map (·.engine.name) = some "fast+cache"
#guard canonicalEngineName "fast+step+block" = "fast+block"
#guard canonicalEngineName "arch" = "arch"
#guard canonicalEngineName "nope" = "nope"
#guard engines.map (·.engine.name) =
  ["fast", "arch", "generated", "fast+cache", "generated+cache", "fast+block", "generated+block"]

end LIFTRV32Sail
