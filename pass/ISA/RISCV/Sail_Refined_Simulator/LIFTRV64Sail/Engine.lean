/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the RV64 engines (`IsaEngine`)

RV64's simulators as LIFT engines (`LIFT/Engine.lean`, `pass/ISA/formats/isa_engine.md`), as RV32's
`LIFTRV32Sail/Engine.lean` has them:
- the reference state `RefState` is the RV64 `RV64_Arch_Model`'s machine and the driver's count of steps since the last
  clock tick, what `Fast_Engine.view` gives;
- the reference `archRef` is `RV64_Arch_Model`'s driver loop: the start of `lift_run64` (`Run.start`: Sail's reset on the
  image, HTIF at `tohost`), `RV64_Arch_Model.driverStep` (Sail's `try_step`, then `tick_clock` every second step; total),
  and the end when HTIF reports it;
- `fastEngine` is the simulator `Fast_Engine`, unchanged: its run is `Fast_Engine.run`, the loop over the state's
  fields; its counters are the steps on the fast path and on the slow path; its commit line is
  `Fast_Engine.commitLine`;
- `generatedEngine` is `Fast_Engine`'s state, guards, decoder and slow path with the fast path's instructions run by
  the functions `isem_gen` generates from their `ISem` terms (`Generated_Engine/`): its run is
  `Generated_Engine.genRun`; its counters are the steps run by the generated functions and on the slow path; its
  commit line is `Fast_Engine.commitLine`;
- `archEngine` is `RV64_Arch_Model` itself with the runner's page table (`Run.fold`, as `Run.run`), one driver step at a
  time (`IsaEngine.ofStep`). After each step it reads the 32 registers into an array (`compactX`), so a register read
  never walks back through every earlier write (`Machine.x` is a function, and each write adds a closure over the
  previous one: without it a long run is quadratic). Its state is the page table, the machine and the tick count;
  its one counter, `arch`, counts the steps; its commit line is `Run.commitLine`.
- `archRunC` is `Run.run` with the same compaction after each step. It is `Run.run` (`compactX a = a`,
  `EngineSound.lean`), so every theorem about `Run.run` holds of it.
- `cacheDispatchEngine code` is the cache dispatch (`Cache_Dispatch`: a decode cache keyed by the physical pc) over
  the instruction code `code`: `cachedEngine` (`fast+cache`) over the hand-written arms, `generatedCacheEngine`
  (`generated+cache`) over the generated arms. `blockDispatchEngine code` is the block dispatch (`Block_Dispatch`:
  basic blocks over the cache, within one physical page) over `code`: `blockEngine` (`fast+block`),
  `generatedBlockEngine` (`generated+block`). Their load, view and commit line are `fast`'s; their counters are the
  steps on the fast path (named as the engine) and on the slow path.
- `knobEngine` is the engine the two knobs compose (`Engine_Knobs.lean`: the code `fast` or `generated`, the
  dispatch `step`, `cache` or `block`), called by its knobs' canonical spelling (`knobEngine_name`); the step
  dispatch's engines are `fast` and `generated` themselves, whose loops are the step dispatch's
  (`Step_Dispatch.loop_hand`, `Step_Dispatch.loop_generated`). `engines` lists the six and `arch`.

`selectEngine name` picks one by name (`lift_run64 engine:<name>`, as RV32's `lift_run`): a knob spelling
(`Knobs.parse`: `fast`, `generated+cache`, `cache`, `fast+cache+block`, ...) stands for its knobs' canonical spelling
(`canonicalEngineName`), and `arch` for the reference itself; any other name, the old words `gen` and `cached`
included, is refused with a message naming the engines there are. `defaultEngine` is the engine `lift_run64` runs
when none is named: `fast`, as RV32's.

The contracts (`IsaEngine.SoundWith archRef`) and the reference loop as the driver loop: `EngineSound.lean`. What a
contract gives on Sail's model: `Sail_Bridge/EngineSail.lean`.
-/
import LIFT.Engine
import LIFTRV64Sail.Fast_Engine.Log
import LIFTRV64Sail.Generated_Engine.Step
import LIFTRV64Sail.Cache_Dispatch.Step
import LIFTRV64Sail.Block_Dispatch.Step
import LIFTRV64Sail.Engine_Knobs
import LIFTRV64Sail.Profile_Fold

namespace LIFTRV64Sail

open LIFT LIFTRV

/-- The reference state of RV64's engines: `RV64_Arch_Model`'s machine, and the driver's count of steps since the last
clock tick (0 or 1). -/
abbrev RefState := RV64_Arch_Model.Machine × Nat

/-- **RV64's reference: `RV64_Arch_Model`'s driver loop**, from `lift_run64`'s start. -/
def archRef : IsaRef RefState where
  start img tohost := (Run.start img tohost, 0)
  step s := some (RV64_Arch_Model.driverStep s.1 s.2).2
  done s := s.1.htif.done

/-- An RV64 engine: an engine over `RefState`. -/
abbrev Engine := IsaEngine RefState

/-! ## `fast`: the simulator `Fast_Engine` -/

/-- `Fast_Engine`, unchanged: `Fast_Engine.load`, the run loop `Fast_Engine.run`, the counting loop
`Fast_Engine.runStats`, `Fast_Engine.view`, `Fast_Engine.commitLine`. -/
def fastEngine : Engine Fast_Engine.M where
  name := "fast"
  load img tohost := Fast_Engine.load img tohost
  run m n := Fast_Engine.run m n
  runStats m n :=
    match Fast_Engine.runStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("fast", n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-! ## `generated`: `Fast_Engine`'s decoder and the functions generated from the `ISem` terms -/

/-- `generated`: `Fast_Engine.load`, the run loop `Generated_Engine.genRun` (`Fast_Engine.loop` with
`Generated_Engine.genStepF`), the counting loop `Generated_Engine.genRunStats`, `Fast_Engine.view`,
`Fast_Engine.commitLine`. -/
def generatedEngine : Engine Fast_Engine.M where
  name := "generated"
  load img tohost := Fast_Engine.load img tohost
  run m n := Generated_Engine.genRun m n
  runStats m n :=
    match Generated_Engine.genRunStats m n with
    | (m', st, left, slow) => ((m', st, left), #[("generated", n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-! ## The cache dispatch, for any instruction code -/

/-- The cache dispatch (`Cache_Dispatch`) over the instruction code `code`, called by its knobs (`<code>+cache`):
`Fast_Engine.load`, the run loop `Cache_Dispatch.run code` (the code's step with a decode cache keyed by the physical
pc, HTIF's `done` tested only after a slow step), the counting loop `Cache_Dispatch.runStats code`,
`Fast_Engine.view`, `Fast_Engine.commitLine`; its counters are the steps on the fast path (named as the engine) and
on the slow path (`slow`). `@[inline]`, so the loop of each engine below is compiled for its literal code. -/
@[inline] def cacheDispatchEngine (code : Instruction_Code.CodeKnob) : Engine Fast_Engine.M where
  name := Knobs.name ⟨code, .cache⟩
  load img tohost := Fast_Engine.load img tohost
  run m n := Cache_Dispatch.run code m n
  runStats m n :=
    match Cache_Dispatch.runStats code m n with
    | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .cache⟩, n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-- `fast+cache`: the cache dispatch over the hand-written arms (`Fast_Engine`'s). -/
def cachedEngine : Engine Fast_Engine.M := cacheDispatchEngine .hand

/-- `generated+cache`: the cache dispatch over the generated arms. -/
def generatedCacheEngine : Engine Fast_Engine.M := cacheDispatchEngine .generated

/-! ## The block dispatch, for any instruction code -/

/-- The block dispatch (`Block_Dispatch`) over the instruction code `code`, called by its knobs (`<code>+block`):
`Fast_Engine.load`, the run loop `Block_Dispatch.run code` (runs of basic blocks over the cache dispatch's decode
cache, each within one physical page, then the cache dispatch's step), the counting loop
`Block_Dispatch.runStats code`, `Fast_Engine.view`, `Fast_Engine.commitLine`; its counters are the steps on the fast
path, in blocks or by the cache dispatch's step (named as the engine), and on the slow path (`slow`). `@[inline]`,
so the loop of each engine below is compiled for its literal code. -/
@[inline] def blockDispatchEngine (code : Instruction_Code.CodeKnob) : Engine Fast_Engine.M where
  name := Knobs.name ⟨code, .block⟩
  load img tohost := Fast_Engine.load img tohost
  run m n := Block_Dispatch.run code m n
  runStats m n :=
    match Block_Dispatch.runStats code m n with
    | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .block⟩, n - left - slow), ("slow", slow)])
  view := Fast_Engine.view
  commitLine := Fast_Engine.commitLine

/-- `fast+block`: the block dispatch over the hand-written arms (`Fast_Engine`'s). -/
def blockEngine : Engine Fast_Engine.M := blockDispatchEngine .hand

/-- `generated+block`: the block dispatch over the generated arms. -/
def generatedBlockEngine : Engine Fast_Engine.M := blockDispatchEngine .generated

/-! ## The knobs -/

/-- **The engine composed by the knobs** (`Engine_Knobs.lean`): the instruction code (`fast`, the hand-written arms;
`generated`) and the dispatch (`step`, `cache`, `block`). Each branch names its code as a literal, so each engine's
loop is compiled for that code alone (the dispatches are `@[specialize code]`). The step dispatch's engines are
`fast` and `generated` themselves, whose loops are the step dispatch's (`Step_Dispatch.loop_hand`,
`Step_Dispatch.loop_generated`). -/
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

/-! ## `arch`: `RV64_Arch_Model` itself -/

/-- The same machine with its 32 registers read once into an array: a register read is then one array access, not a
walk back through every earlier write. -/
def compactX (a : RV64_Arch_Model.Machine) : RV64_Arch_Model.Machine :=
  let arr : Array (BitVec 64) := Array.ofFn (n := 32) fun j => a.x j
  { a with x := fun j => arr[j.val]'(by simp [arr, j.isLt]) }

/-- The state of the engine `arch`: the runner's page table, the machine, the driver's tick count. -/
structure ArchState where
  pages : Std.HashMap Nat ByteArray
  m     : RV64_Arch_Model.Machine
  cnt   : Nat

/-- One step of `arch`: `RV64_Arch_Model`'s driver step, the runner's fold of the step's bytes into the page table
(`Run.fold`), and the registers compacted. -/
def archStep (s : ArchState) : ArchState :=
  let (st, m', cnt') := RV64_Arch_Model.driverStep s.m s.cnt
  let (pages, m'') := Run.fold s.pages s.m st m'
  ⟨pages, compactX m'', cnt'⟩

/-- The start of `arch` for a program image: the image's page table, `lift_run64`'s start machine (with a core
profile's settings, Sail's by default), the count 0. The machine's memory is the table's (`Run.memOfPages` of the table
built once here): it is `Run.start`'s memory, `Run.memOfImage img`, by definition, but `Run.memOfImage` compiles to a
function of the image and the address, which builds the image's table again at every byte read, until the first store
replaces the memory. -/
def archLoad (prof : RV64_Arch_Model.Profile64 := {}) (img : HDLProof.Run.Image) (tohost : Option Nat) : ArchState :=
  let pages := Run.pagesOfImage img
  ⟨pages, { Run.start img tohost prof with mem := Run.memOfPages pages }, 0⟩

/-- The commit line of a step of `arch`: `lift_run64`'s line, from the machine before and after. -/
def archCommitLine (s s' : ArchState) : Option String :=
  Run.commitLine s.m (RV64_Arch_Model.try_step s.m).1 s'.m

/-- `RV64_Arch_Model` as an engine: `IsaEngine.ofStep` on `archStep`, the view the machine and the count. -/
def archEngine : Engine ArchState :=
  IsaEngine.ofStep "arch" (archLoad {}) (fun s => some (archStep s)) (fun s => s.m.htif.done) (fun s => (s.m, s.cnt))
    archCommitLine

/-- **`Run.run` with the registers compacted after each step**: the loop `lift_run64 engine:arch` runs (equal to
`Run.run`, `EngineSound.lean`). -/
def archRunC (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (cnt : Nat) :
    Nat → RV64_Arch_Model.Machine × Nat × Run.Stop
  | 0 => (m, 0, .fuel)
  | n + 1 =>
    if m.htif.done then (m, n + 1, .done)
    else
      let (st, m', cnt') := RV64_Arch_Model.driverStep m cnt
      let (pages, m') := Run.fold pages m st m'
      archRunC pages (compactX m') cnt' n

/-! ## The engines there are -/

/-- The engines `lift_run64` can run, by their canonical names: the six knob engines and `arch`. -/
def engines : List (AnyEngine RefState) :=
  [⟨_, knobEngine ⟨.hand, .step⟩⟩, ⟨_, archEngine⟩, ⟨_, knobEngine ⟨.generated, .step⟩⟩,
    ⟨_, knobEngine ⟨.hand, .cache⟩⟩, ⟨_, knobEngine ⟨.generated, .cache⟩⟩, ⟨_, knobEngine ⟨.hand, .block⟩⟩,
    ⟨_, knobEngine ⟨.generated, .block⟩⟩]

#guard engines.map (·.engine.name) =
  ["fast", "arch", "generated", "fast+cache", "generated+cache", "fast+block", "generated+block"]

/-! ## Choosing an engine -/

/-- The engine `lift_run64` runs when none is named. -/
def defaultEngine : String := "fast"

/-- The canonical name `lift_run64 engine:<name>` stands for: a knob spelling (`Knobs.parse`) stands for its knobs'
canonical spelling; any other name stands for itself (`arch`, or a name no engine has). -/
def canonicalEngineName (name : String) : String :=
  match Knobs.parse name with
  | some kn => kn.name
  | none => name

/-- The engine `lift_run64 engine:<name>` selects, or a message naming the engines there are. -/
def selectEngine (name : String) : Except String (AnyEngine RefState) :=
  select engines (canonicalEngineName name)

#guard canonicalEngineName "cache" = "fast+cache"
#guard canonicalEngineName "block" = "fast+block"
#guard canonicalEngineName "generated+cache+block" = "generated+block"
#guard canonicalEngineName "fast+step+block" = "fast+block"
#guard canonicalEngineName "cached" = "cached"
#guard canonicalEngineName "gen" = "gen"
#guard canonicalEngineName "arch" = "arch"
#guard canonicalEngineName "nope" = "nope"
#guard (selectEngine "cached").toOption.isNone
#guard (selectEngine "gen").toOption.isNone
#guard (selectEngine "nope").toOption.isNone
#guard (selectEngine "cache").toOption.map (·.engine.name) = some "fast+cache"
#guard (selectEngine "arch").toOption.map (·.engine.name) = some "arch"
#guard (selectEngine defaultEngine).toOption.isSome
#guard (Knobs.all.map fun kn => (selectEngine kn.name).toOption.map (·.engine.name)) = Knobs.all.map (some ·.name)

end LIFTRV64Sail
