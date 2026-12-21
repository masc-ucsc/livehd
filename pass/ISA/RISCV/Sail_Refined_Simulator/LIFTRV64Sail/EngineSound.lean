/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the engines' contracts

Each RV64 engine of `Engine.lean` has LIFT's contract against `archRef` (`IsaEngine.SoundWith`, `LIFT/Engine.lean`):
from every state with the engine's invariant, a run of `n` steps keeps the invariant and is `n` steps of `Arch_Model`'s
driver loop on the view, with the same stop and the same steps left; the loaded state stands for `lift_run64`'s
start; the counting run is the run. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`.
- `archRef_runN`: the reference loop is the driver loop of `Arch_Facts` (`Sail_Bridge.driverRun`, the loop of the
  theorems about Sail): the same machine, steps left and stop;
- `fastEngine_sound`: `fast` with `Fast_Engine`'s invariant (`Fast_Arch_Proof.Inv`), from `runN_view` and
  `loop_eq_runN` (`Fast_Arch_Proof/ArchFast.lean`); `fastEngine_load_inv`, `fastEngine_run_view`;
- `generatedEngine_sound`: `generated` with `Fast_Engine`'s invariant, from `genRun_view` (its step is `Arch_Model`'s
  driver step on the view by the compiler's theorem, `Generated_Engine/Sound.lean`) and `genRunStats_run`;
  `generatedEngine_load_inv`, `generatedEngine_run_view`;
- `archEngine_sound`: `arch` with the runner's invariant (`ArchInv`: the page table's pages hold 4096 bytes and its
  memory is the machine's), from the fold of every step (`Arch_Facts`: `fold_step_all`, `fold_step_machine`) and
  `compactX_eq`; `archEngine_load_inv`;
- `archRunC_eq_run`: `lift_run64 engine:arch`'s loop is `Run.run`.
No engine here has checkpoints, so the contract's checkpoint part holds vacuously.
-/
import LIFTRV64Sail.Engine
import LIFTRV64Sail.Fast_Arch_Proof.ArchFast
import LIFTRV64Sail.Fast_Arch_Proof.Loader
import LIFTRV64Sail.Generated_Engine.Sound

namespace LIFTRV64Sail

open LIFT LIFTRV

/-! ## The reference loop -/

/-- The runner's stop reason of a LIFT stop (the driver step is total, so a run never stops as `unsupported`). -/
def toRunStop : LIFT.Stop → Run.Stop
  | .done => .done
  | _ => .fuel

/-- **The reference loop is `Arch_Model`'s driver loop** (`Sail_Bridge.driverRun`): the same machine, the same steps
left and the same stop. -/
theorem archRef_runN : ∀ (n : Nat) (m : Arch_Model.Machine) (cnt : Nat),
    (archRef.runN n (m, cnt)).1.1 = (Sail_Bridge.driverRun m cnt n).1 ∧
      (archRef.runN n (m, cnt)).2.2 = (Sail_Bridge.driverRun m cnt n).2.1 ∧
      toRunStop (archRef.runN n (m, cnt)).2.1 = (Sail_Bridge.driverRun m cnt n).2.2
  | 0, _, _ => ⟨rfl, rfl, rfl⟩
  | n + 1, m, cnt => by
    by_cases hd : m.htif.done = true
    · simp [IsaRef.runN, runByStep, Sail_Bridge.driverRun, archRef, hd, toRunStop]
    · have hd' : m.htif.done = false := by simpa using hd
      have e1 : archRef.runN (n + 1) (m, cnt) =
          archRef.runN n ((Arch_Model.driverStep m cnt).2.1, (Arch_Model.driverStep m cnt).2.2) := by
        simp only [IsaRef.runN, runByStep, archRef, hd', Bool.false_eq_true, ite_false]
      have e2 : Sail_Bridge.driverRun m cnt (n + 1) =
          Sail_Bridge.driverRun (Arch_Model.driverStep m cnt).2.1 (Arch_Model.driverStep m cnt).2.2 n := by
        simp only [Sail_Bridge.driverRun, hd', Bool.false_eq_true, ite_false]
      rw [e1, e2]
      exact archRef_runN n _ _

/-- When the reference run reports HTIF's `done`, so does the driver loop, at the same machine. -/
theorem archRef_runN_done (n : Nat) (m : Arch_Model.Machine) (cnt : Nat)
    (hd : (archRef.runN n (m, cnt)).2.1 = .done) :
    (Sail_Bridge.driverRun m cnt n).2.2 = .done ∧ (Sail_Bridge.driverRun m cnt n).1 = (archRef.runN n (m, cnt)).1.1 := by
  obtain ⟨h1, -, h3⟩ := archRef_runN n m cnt
  rw [hd] at h3
  exact ⟨h3.symm, h1.symm⟩

/-! ## `fast` -/

/-- **`fast` has LIFT's contract against `Arch_Model`'s driver loop**, with `Fast_Engine`'s invariant. -/
theorem fastEngine_sound : fastEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Arch_Proof.view_load img tohost {}
  run s h n := by
    show Fast_Arch_Proof.Inv (Fast_Engine.run s n).1 ∧
      (Fast_Engine.view (Fast_Engine.run s n).1, (Fast_Engine.run s n).2) = archRef.runN n (Fast_Engine.view s)
    rw [Fast_Arch_Proof.run_eq_runN]
    exact Fast_Arch_Proof.runN_view n s h
  stats s n := by
    have e := Fast_Arch_Proof.runStats_run s n
    show (match Fast_Engine.runStats s n with
      | (m', st, left, slow) => ((m', st, left), #[("fast", n - left - slow), ("slow", slow)])).1 = Fast_Engine.run s n
    rw [← e]
  ckpt _ _ h := by simp [fastEngine] at h

/-- `fast`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem fastEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (fastEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-- **`fast`'s run from a loaded image is `Arch_Model`'s driver loop from `lift_run64`'s start**, seen through the
view. -/
theorem fastEngine_run_view (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (fastEngine.view (fastEngine.run (fastEngine.load img tohost) n).1, (fastEngine.run (fastEngine.load img tohost) n).2) =
      archRef.runN n (Run.start img tohost, 0) :=
  fastEngine_sound.run_load img tohost (fastEngine_load_inv img tohost) n

/-! ## `generated` -/

/-- **`generated` has LIFT's contract against `Arch_Model`'s driver loop**, with `Fast_Engine`'s invariant. -/
theorem generatedEngine_sound : generatedEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Arch_Proof.view_load img tohost {}
  run s h n := by
    show Fast_Arch_Proof.Inv (Generated_Engine.genRun s n).1 ∧
      (Fast_Engine.view (Generated_Engine.genRun s n).1, (Generated_Engine.genRun s n).2) =
        archRef.runN n (Fast_Engine.view s)
    exact Generated_Engine.genRun_view s h n
  stats s n := by
    have e := Generated_Engine.genRunStats_run s n
    show (match Generated_Engine.genRunStats s n with
      | (m', st, left, slow) => ((m', st, left), #[("generated", n - left - slow), ("slow", slow)])).1 =
        Generated_Engine.genRun s n
    rw [← e]
  ckpt _ _ h := by simp [generatedEngine] at h

/-- `generated`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem generatedEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (generatedEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-- **`generated`'s run from a loaded image is `Arch_Model`'s driver loop from `lift_run64`'s start**, seen through
the view. -/
theorem generatedEngine_run_view (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (generatedEngine.view (generatedEngine.run (generatedEngine.load img tohost) n).1,
      (generatedEngine.run (generatedEngine.load img tohost) n).2) = archRef.runN n (Run.start img tohost, 0) :=
  generatedEngine_sound.run_load img tohost (generatedEngine_load_inv img tohost) n

/-! ## `arch` -/

/-- `compactX` leaves the machine as it is. -/
theorem compactX_eq (a : Arch_Model.Machine) : compactX a = a := by
  simp [compactX]

/-- **`lift_run64 engine:arch`'s loop is `Run.run`.** -/
theorem archRunC_eq_run : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (cnt : Nat),
    archRunC pages m cnt n = Run.run pages m cnt n
  | 0, _, _, _ => rfl
  | n + 1, pages, m, cnt => by
    unfold archRunC Run.run
    split
    · rfl
    · simp only [compactX_eq]
      exact archRunC_eq_run n _ _ _

/-- The invariant of `arch`'s state: the page table's pages hold 4096 bytes, and its memory is the machine's. -/
def ArchInv (s : ArchState) : Prop := Run.PagesOK s.pages ∧ Run.memOfPages s.pages = s.m.mem

/-- One step of `arch` keeps the invariant and is `Arch_Model`'s driver step. -/
theorem archStep_spec (s : ArchState) (h : ArchInv s) :
    ArchInv (archStep s) ∧ ((archStep s).m, (archStep s).cnt) = (Arch_Model.driverStep s.m s.cnt).2 := by
  obtain ⟨h1, h2, h3⟩ := Sail_Bridge.fold_step_all s.cnt h.1 h.2
  have hm := Sail_Bridge.fold_step_machine s.cnt h.1 h.2
  unfold archStep
  generalize hD : Arch_Model.driverStep s.m s.cnt = D at h1 h2 h3 hm
  obtain ⟨st, m', cnt'⟩ := D
  simp only at h1 h2 h3 hm ⊢
  generalize hF : Run.fold s.pages s.m st m' = F at h1 h2 h3 hm
  obtain ⟨pages, m''⟩ := F
  simp only at h1 h2 h3 hm ⊢
  rw [compactX_eq]
  exact ⟨⟨h2, h3⟩, by rw [hm]⟩

/-- **`arch` has LIFT's contract against `Arch_Model`'s driver loop**, with the runner's invariant. -/
theorem archEngine_sound : archEngine.SoundWith archRef ArchInv :=
  IsaEngine.ofStep_sound "arch" (archLoad {}) (fun s => some (archStep s)) (fun s => s.m.htif.done)
    (fun s => (s.m, s.cnt)) archCommitLine archRef ArchInv (fun _ _ => rfl)
    (fun s h => ⟨fun s' e => by cases e; exact (archStep_spec s h).1, by
      simp only [Option.map_some, archRef, (archStep_spec s h).2]⟩)
    (fun _ => rfl)

/-- `arch`'s loaded state has the runner's invariant, for every image and profile. -/
theorem archEngine_load_inv (prof : Arch_Model.Profile64) (img : HDLProof.Run.Image) (tohost : Option Nat) :
    ArchInv (archLoad prof img tohost) :=
  ⟨Run.pagesOfImage_ok img, rfl⟩

end LIFTRV64Sail
