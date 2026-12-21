/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the RV64 engines (`IsaEngine`)

RV64's simulators as LIFT engines (`LIFT/Engine.lean`, `pass/ISA/formats/isa_engine.md`), as RV32's
`LIFTRV32Sail/Engine.lean` has them:
- the reference state `RefState` is the RV64 `Arch_Model`'s machine and the driver's count of steps since the last
  clock tick, what `Fast_Engine.view` gives;
- the reference `archRef` is `Arch_Model`'s driver loop: the start of `lift_run64` (`Run.start`: Sail's reset on the
  image, HTIF at `tohost`), `Arch_Model.driverStep` (Sail's `try_step`, then `tick_clock` every second step; total),
  and the end when HTIF reports it;
- `fastEngine` is the simulator `Fast_Engine`, unchanged: its run is `Fast_Engine.run`, the loop over the state's
  fields; its counters are the steps on the fast path and on the slow path; its commit line is
  `Fast_Engine.commitLine`;
- `generatedEngine` is `Fast_Engine`'s state, guards, decoder and slow path with the fast path's instructions run by
  the functions `isem_gen` generates from their `ISem` terms (`Generated_Engine/`): its run is
  `Generated_Engine.genRun`; its counters are the steps run by the generated functions and on the slow path; its
  commit line is `Fast_Engine.commitLine`;
- `archEngine` is `Arch_Model` itself with the runner's page table (`Run.fold`, as `Run.run`), one driver step at a
  time (`IsaEngine.ofStep`). After each step it reads the 32 registers into an array (`compactX`), so a register read
  never walks back through every earlier write (`Machine.x` is a function, and each write adds a closure over the
  previous one: without it a long run is quadratic). Its state is the page table, the machine and the tick count;
  its one counter, `arch`, counts the steps; its commit line is `Run.commitLine`.
- `archRunC` is `Run.run` with the same compaction after each step: the loop `lift_run64 engine:arch` runs. It is
  `Run.run` (`compactX a = a`, `EngineSound.lean`), so every theorem about `Run.run` holds of it.

The contracts (`IsaEngine.SoundWith archRef`) and the reference loop as the driver loop: `EngineSound.lean`. What a
contract gives on Sail's model: `Sail_Bridge/EngineSail.lean`.
-/
import LIFT.Engine
import LIFTRV64Sail.Fast_Engine.Log
import LIFTRV64Sail.Generated_Engine.Step

namespace LIFTRV64Sail

open LIFT LIFTRV

/-- The reference state of RV64's engines: `Arch_Model`'s machine, and the driver's count of steps since the last
clock tick (0 or 1). -/
abbrev RefState := Arch_Model.Machine × Nat

/-- **RV64's reference: `Arch_Model`'s driver loop**, from `lift_run64`'s start. -/
def archRef : IsaRef RefState where
  start img tohost := (Run.start img tohost, 0)
  step s := some (Arch_Model.driverStep s.1 s.2).2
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

/-! ## `arch`: `Arch_Model` itself -/

/-- The same machine with its 32 registers read once into an array: a register read is then one array access, not a
walk back through every earlier write. -/
def compactX (a : Arch_Model.Machine) : Arch_Model.Machine :=
  let arr : Array (BitVec 64) := Array.ofFn (n := 32) fun j => a.x j
  { a with x := fun j => arr[j.val]'(by simp [arr, j.isLt]) }

/-- The state of the engine `arch`: the runner's page table, the machine, the driver's tick count. -/
structure ArchState where
  pages : Std.HashMap Nat ByteArray
  m     : Arch_Model.Machine
  cnt   : Nat

/-- One step of `arch`: `Arch_Model`'s driver step, the runner's fold of the step's bytes into the page table
(`Run.fold`), and the registers compacted. -/
def archStep (s : ArchState) : ArchState :=
  let (st, m', cnt') := Arch_Model.driverStep s.m s.cnt
  let (pages, m'') := Run.fold s.pages s.m st m'
  ⟨pages, compactX m'', cnt'⟩

/-- The start of `arch` for a program image: the image's page table, `lift_run64`'s start machine (with a core
profile's settings, Sail's by default), the count 0. -/
def archLoad (prof : Arch_Model.Profile64 := {}) (img : HDLProof.Run.Image) (tohost : Option Nat) : ArchState :=
  ⟨Run.pagesOfImage img, Run.start img tohost prof, 0⟩

/-- The commit line of a step of `arch`: `lift_run64`'s line, from the machine before and after. -/
def archCommitLine (s s' : ArchState) : Option String :=
  Run.commitLine s.m (Arch_Model.try_step s.m).1 s'.m

/-- `Arch_Model` as an engine: `IsaEngine.ofStep` on `archStep`, the view the machine and the count. -/
def archEngine : Engine ArchState :=
  IsaEngine.ofStep "arch" (archLoad {}) (fun s => some (archStep s)) (fun s => s.m.htif.done) (fun s => (s.m, s.cnt))
    archCommitLine

/-- **`Run.run` with the registers compacted after each step**: the loop `lift_run64 engine:arch` runs (equal to
`Run.run`, `EngineSound.lean`). -/
def archRunC (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (cnt : Nat) :
    Nat → Arch_Model.Machine × Nat × Run.Stop
  | 0 => (m, 0, .fuel)
  | n + 1 =>
    if m.htif.done then (m, n + 1, .done)
    else
      let (st, m', cnt') := Arch_Model.driverStep m cnt
      let (pages, m') := Run.fold pages m st m'
      archRunC pages (compactX m') cnt' n

end LIFTRV64Sail
