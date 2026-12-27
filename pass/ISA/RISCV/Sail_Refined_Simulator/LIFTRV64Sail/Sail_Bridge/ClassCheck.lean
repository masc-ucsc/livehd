/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the class check is sound

`Class_Check.lean` computes the class `StepOK64` (`Step.lean`) on `RV64_Arch_Model`'s machine (`stepFail`), and a run's
(`classOKP`, `classLoop`: what `lift_run64 check:class` runs). Here, kernel-only:
- **each check gives its predicate**: `memOK_sound` (`MemOK`), `devOK_sound` (`DevOK`), `fetchFault_sound` (`FetchFault`), `walkFail_sound` (`WalkOK`),
  `xlatFail_sound` (`XlatW`), `dataFail_sound` (`LoadOK`, `StoreOK`), `amoFail_sound` (`AmoAccOK`),
  `memSideFail_sound` (`MemSide`), `fetchFail_sound` (`FetchOK`), `intrOK_sound` (`IntrOK`), and
  **`stepFail_sound : stepFail a = none → StepOK64 a`**;
- **a run**: `classOKP_sound : classOKP n pages m cnt = true → RunOKP n pages m cnt` (the runner's loop), and
  `classOKP_runOK` (`RunOK`, the driver loop, from a table whose pages hold 4096 bytes and whose memory is the
  machine's: the fold's machine is the step's, `fold_step_machine`);
- **Sail's end when the check passes**: `lift_eq_sail_to_end_from_image64_class` (the runner's loop from a program
  image), `engine_eq_sail_to_end_from_image64_class` (every engine with LIFT's contract),
  `selectEngine_eq_sail_to_end_from_image64_class` (whatever `lift_run64 engine:<name>` selects), and
  `check_class_eq_sail_to_end` (`lift_run64 check:class`'s own loop: when it reports every step in the class and the
  run ends with HTIF's `done`, Sail's start sequence and its own `loop ()` end with the loop's exit code);
- **the logging run** (`lift_run64 log:commits:`, `IsaEngine.logRun`): `selectEngine_logRun_eq_sail_to_end_from_image64`
  (under `RunOK`) and `selectEngine_logRun_eq_sail_to_end_from_image64_class` (when the check passes): whenever it
  returns with HTIF's `done`, Sail ends with its exit code (`selectEngine_logRun`, `EngineLog.lean`: it ends where the
  run ends).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.EngineSail
import LIFTRV64Sail.Class_Check
import LIFTRV64Sail.EngineLog

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions LIFT

variable {a : RV64_Arch_Model.Machine}

/-! ## A step -/

theorem memOK_sound {x : BitVec 64} {n : Nat} (h : Class_Check.memOK a x n = true) : MemOK a x n := by
  simp only [Class_Check.memOK, Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_eq_eq_not, Bool.not_true] at h
  obtain ⟨⟨⟨⟨h0, h1⟩, h2⟩, h3⟩, h4⟩ := h
  exact ⟨h0, fun k hk => ⟨by omega, by omega⟩, h3, h4⟩

theorem devOK_sound {x : BitVec 64} {n : Nat} (h : Class_Check.devOK a x n = true) : DevOK a x n := by
  simp only [Class_Check.devOK, Bool.and_eq_true, Bool.or_eq_true, beq_iff_eq, Bool.not_eq_eq_eq_not,
    Bool.not_true] at h
  obtain ⟨hw, hd⟩ := h
  refine ⟨by rcases hw with ((h1 | h1) | h1) | h1 <;> simp [Width, h1], ?_⟩
  rcases hd with hd | hd
  · exact Or.inl hd
  · cases hr : RV64_Arch_Model.within_mmio_readable a x n
    · exact Or.inr ⟨rfl, hd⟩
    · exact Or.inl rfl

theorem fetchFault_sound {pa : BitVec 64} (h : Class_Check.fetchFault a pa = true) : FetchFault a pa := by
  simp only [Class_Check.fetchFault, Bool.and_eq_true, Bool.not_eq_eq_eq_not, Bool.not_true] at h
  exact h

theorem amoArch_sound {x : BitVec 64} {w : Nat} (h : Class_Check.amoArch a x w = true) : AmoArch a x w := by
  simp only [Class_Check.amoArch, Bool.and_eq_true, decide_eq_true_eq] at h
  obtain ⟨⟨⟨h0, h1⟩, h2⟩, h3⟩ := h
  exact ⟨memOK_sound h0, h1, h2, h3⟩

theorem walkFail_sound (vpn : BitVec 27) :
    ∀ (l : Nat) (base : BitVec 44), Class_Check.walkFail a vpn base l = none → WalkOK a vpn base l
  | 0, base, h => by
    simp only [Class_Check.walkFail] at h
    split at h
    · rename_i hm; exact memOK_sound hm
    · cases h
  | l + 1, base, h => by
    simp only [Class_Check.walkFail] at h
    split at h
    · rename_i hm
      refine ⟨memOK_sound hm, fun hi hl => ?_⟩
      split at h
      · exact walkFail_sound vpn l _ h
      · rename_i hc
        simp only [Bool.and_eq_true, Bool.not_eq_eq_eq_not, Bool.not_true] at hc
        exact absurd ⟨hi, hl⟩ hc
    · cases h

theorem xlatFail_sound {v : BitVec 64} {ac : RV64_Arch_Model.AccessType} (h : Class_Check.xlatFail a v ac = none) :
    XlatW a v ac := by
  intro hm
  simp only [Class_Check.xlatFail, hm, ite_true] at h
  exact walkFail_sound _ 2 _ h

theorem dataFail_sound {k : Class_Check.Acc} {x : BitVec 64} {w : Nat} {ac : RV64_Arch_Model.AccessType}
    (h : Class_Check.dataFail k a x w ac = none) :
    XlatW a x ac ∧ ∀ pa, RV64_Arch_Model.xlatPA a x ac = .Ok pa → memOK64 a w pa := by
  unfold Class_Check.dataFail at h
  cases hx : Class_Check.xlatFail a x ac with
  | some p => rw [hx] at h; cases h
  | none =>
    rw [hx] at h
    refine ⟨xlatFail_sound hx, fun pa hpa => ?_⟩
    rw [hpa] at h
    simp only at h
    split at h
    · rename_i hc
      simp only [Bool.or_eq_true] at hc
      rcases hc with hc | hc
      · exact Or.inl (memOK_sound hc)
      · exact Or.inr (devOK_sound hc)
    · cases h

theorem amoFail_sound {x : BitVec 64} {w : Nat} (h : Class_Check.amoFail a x w = none) : AmoAccOK a x w := by
  unfold Class_Check.amoFail at h
  cases hx : Class_Check.xlatFail a x .ReadWrite with
  | some p => rw [hx] at h; cases h
  | none =>
    rw [hx] at h
    refine ⟨xlatFail_sound hx, ?_⟩
    cases hp : RV64_Arch_Model.xlatPA a x .ReadWrite with
    | Err e => rw [hp] at h; cases h
    | Ok pa =>
      rw [hp] at h
      simp only at h
      split at h
      · rename_i hc; exact ⟨pa, rfl, amoArch_sound hc⟩
      · cases h

theorem memSideFail_sound {i : RV64_Arch_Model.Instr} (h : Class_Check.memSideFail a i = none) : MemSide a i := by
  cases i
  all_goals first
    | exact True.intro
    | exact dataFail_sound h
    | exact amoFail_sound h

theorem fetchFail_sound (h : Class_Check.fetchFail a = none) : FetchOK a := by
  unfold Class_Check.fetchFail at h
  by_cases hm : Class_Check.misaligned a = true
  · exact Or.inl hm
  · right
    rw [ite_eq_right hm] at h
    cases hx : Class_Check.xlatFail a a.pc .InstructionFetch with
    | some p => rw [hx] at h; cases h
    | none =>
      rw [hx] at h
      refine ⟨xlatFail_sound hx, fun pa hpa => ?_⟩
      rw [hpa] at h
      simp only at h
      by_cases hf : Class_Check.fetchFault a pa = true
      · exact Or.inl (fetchFault_sound hf)
      right
      rw [ite_eq_right (by simp [hf])] at h
      by_cases h1 : Class_Check.memOK a pa 2 = true
      · rw [ite_eq_right (by simp [h1])] at h
        refine ⟨memOK_sound h1, fun hrvc => ?_⟩
        rw [ite_eq_right (by simp [hrvc])] at h
        cases hx2 : Class_Check.xlatFail a (a.pc + 2#64) .InstructionFetch with
        | some p => rw [hx2] at h; cases h
        | none =>
          rw [hx2] at h
          refine ⟨xlatFail_sound hx2, fun pa2 hpa2 => ?_⟩
          rw [hpa2] at h
          simp only at h
          split at h
          · rename_i hc
            simp only [Bool.or_eq_true] at hc
            rcases hc with hc | hc
            · exact Or.inl (memOK_sound hc)
            · exact Or.inr (fetchFault_sound hc)
          · cases h
      · rw [ite_eq_left (by simpa using h1)] at h
        cases h

theorem intrOK_sound (h : Class_Check.intrOK a = true) : IntrOK a := by
  simp only [Class_Check.intrOK, Bool.or_eq_true, beq_iff_eq] at h
  exact h

theorem stepInstr_eq : Class_Check.stepInstr a = instrOf a := rfl

/-- **The class check of a step is sound**: when `stepFail` finds no condition failing, the step is in the class. -/
theorem stepFail_sound (h : Class_Check.stepFail a = none) : StepOK64 a := by
  unfold Class_Check.stepFail at h
  by_cases hi : Class_Check.intrOK a = true
  · rw [ite_eq_right (by simp [hi])] at h
    refine ⟨intrOK_sound hi, fun hd => ?_, fun i hin => ?_⟩
    · rw [hd] at h
      simp only at h
      cases hf : Class_Check.fetchFail a with
      | some f => rw [hf] at h; cases h
      | none => exact fetchFail_sound hf
    · cases hd : RV64_Arch_Model.dispatchInterrupt a a.priv with
      | some q => simp [instrOf, hd] at hin
      | none =>
        rw [hd] at h
        simp only at h
        cases hf : Class_Check.fetchFail a with
        | some f => rw [hf] at h; cases h
        | none =>
          rw [hf] at h
          simp only at h
          rw [stepInstr_eq, hin] at h
          exact memSideFail_sound h
  · rw [ite_eq_left (by simpa using hi)] at h
    cases h

/-! ## A run -/

/-- **The class check of the runner's run is sound** (`RunOKP`). -/
theorem classOKP_sound : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (cnt : Nat),
    Class_Check.classOKP n pages m cnt = true → RunOKP n pages m cnt
  | 0, _, _, _, _ => trivial
  | n + 1, pages, m, cnt, h => by
    intro hd
    simp only [Class_Check.classOKP, hd, Bool.false_or, Bool.and_eq_true, Option.isNone_iff_eq_none] at h
    exact ⟨stepFail_sound h.1, classOKP_sound n _ _ _ h.2⟩

/-- **The class check of the runner's run gives the driver loop's class** (`RunOK`), from a table whose pages hold
4096 bytes and whose memory is the machine's. -/
theorem classOKP_runOK : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (cnt : Nat),
    Class_Check.classOKP n pages m cnt = true → LIFTRV64Sail.Run.PagesOK pages →
    LIFTRV64Sail.Run.memOfPages pages = m.mem → RunOK n m cnt
  | 0, _, _, _, _, _, _ => trivial
  | n + 1, pages, m, cnt, h, hp, hi => by
    intro hd
    simp only [Class_Check.classOKP, hd, Bool.false_or, Bool.and_eq_true, Option.isNone_iff_eq_none] at h
    obtain ⟨-, hp', hi'⟩ := fold_step_all cnt hp hi
    have hm := fold_step_machine cnt hp hi
    refine ⟨stepFail_sound h.1, ?_⟩
    have ih := classOKP_runOK n _ _ _ h.2 hp' hi'
    rw [hm] at ih
    exact ih

/-- The class check of a run from a program image gives `RunOK` from its start. -/
theorem classOKP_image_runOK (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat)
    (h : Class_Check.classOKP n (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 = true) :
    RunOK n (LIFTRV64Sail.Run.start img tohost) 0 :=
  classOKP_runOK n _ _ 0 h (LIFTRV64Sail.Run.pagesOfImage_ok img) rfl

/-! ## Sail's end when the check passes -/

/-- **`RV64_Arch_Model` = Sail from a program image to the program's end, when the class check passes** (the runner's
loop, `Run.run`, as `lift_run64` runs it): the image's entry even, the run ending with HTIF's `done` within
`n ≤ 2 ^ 62` steps, and `classOKP` on it. -/
theorem lift_eq_sail_to_end_from_image64_class (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62)
    (hc : Class_Check.classOKP n (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 = true)
    (hd : (LIFTRV64Sail.Run.run (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 n).2.2 =
      .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (LIFTRV64Sail.Run.run (LIFTRV64Sail.Run.pagesOfImage img)
        (LIFTRV64Sail.Run.start img tohost) 0 n).1.htif.exit_code :=
  lift_eq_sail_to_end_from_image64_run img tohost heven n hn (classOKP_sound n _ _ 0 hc) hd

/-- **Every RV64 engine with the contract runs as Sail to the program's end, when the class check passes.** -/
theorem engine_eq_sail_to_end_from_image64_class {σ : Type} (E : IsaEngine RefState σ) (Inv : σ → Prop)
    (hE : E.SoundWith archRef Inv) (img : HDLProof.Run.Image) (tohost : Option Nat) (hl : Inv (E.load img tohost))
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62)
    (hc : Class_Check.classOKP n (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 = true)
    (hd : (E.run (E.load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (E.view (E.run (E.load img tohost) n).1).1.htif.exit_code :=
  engine_eq_sail_to_end_from_image64 E Inv hE img tohost hl heven n hn (classOKP_image_runOK img tohost n hc) hd

/-- **Whatever engine `lift_run64 engine:<name>` selects runs as Sail to the program's end, when the class check
passes.** -/
theorem selectEngine_eq_sail_to_end_from_image64_class {name : String} {b : AnyEngine RefState}
    (h : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62)
    (hc : Class_Check.classOKP n (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 = true)
    (hd : (b.engine.run (b.engine.load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1.htif.exit_code :=
  selectEngine_eq_sail_to_end_from_image64 h img tohost heven n hn (classOKP_image_runOK img tohost n hc) hd

/-- **`lift_run64 check:class` is sound**: when its loop (`classLoop` from `classStart`, `n` steps) reports no step
outside the class and stops with HTIF's `done`, and the image's entry is even and `n ≤ 2 ^ 62`, Sail's own start
sequence followed by its own `loop ()`, from the oracle's start state with the whole RAM filled, returns in a state
whose `htif_done` is true and whose `htif_exit_code` is the loop's exit code; and every engine `lift_run64` selects
gives that end too (`selectEngine_eq_sail_to_end_from_image64_class`, with `Class_Check.classLoop_image`). -/
theorem check_class_eq_sail_to_end (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0)
    (n : Nat) (hn : n ≤ 2 ^ 62)
    (hc : (Class_Check.classLoop (Class_Check.classStart img tohost).1 (Class_Check.classStart img tohost).2 0 0 none 0
      n).2.1 = none)
    (hd : (Class_Check.classLoop (Class_Check.classStart img tohost).1 (Class_Check.classStart img tohost).2 0 0 none 0
      n).1.2.2 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (Class_Check.classLoop (Class_Check.classStart img tohost).1
        (Class_Check.classStart img tohost).2 0 0 none 0 n).1.1.htif.exit_code := by
  have hrun := Class_Check.classLoop_run n (Class_Check.classStart img tohost).1 (Class_Check.classStart img tohost).2 0 0
    none 0
  rw [Class_Check.classStart_eq] at hrun hc hd ⊢
  rw [hrun] at hd ⊢
  exact lift_eq_sail_to_end_from_image64_class img tohost heven n hn (Class_Check.classLoop_image img tohost n hc) hd

/-! ## The logging run -/

/-- **The logging run runs as Sail to the program's end** (`lift_run64 engine:<name> log:commits:<file>`): whatever
engine the selector returns, whenever its logging run returns from the loaded image with HTIF's `done` within
`n ≤ 2 ^ 62` steps, the reference run's steps in the class (`RunOK`) and the entry even, Sail's start sequence and its
own `loop ()` end with the logging run's exit code. -/
theorem selectEngine_logRun_eq_sail_to_end_from_image64 {name : String} {b : AnyEngine RefState}
    (h : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (emit : String → IO Unit) (w : Void IO.RealWorld) (r : (b.σ × LIFT.Stop × Nat) × Counters)
    (w' : Void IO.RealWorld) (hl : b.engine.logRun emit (b.engine.load img tohost) n w = .ok r w')
    (hd : r.1.2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (b.engine.view r.1.1).1.htif.exit_code := by
  have e := (selectEngine_logRun h img tohost emit n w r w' hl).2
  have e1 : b.engine.view r.1.1 = b.engine.view (b.engine.run (b.engine.load img tohost) n).1 := (Prod.mk.inj e).1
  have e2 : r.1.2 = (b.engine.run (b.engine.load img tohost) n).2 := (Prod.mk.inj e).2
  rw [e1]
  rw [e2] at hd
  exact selectEngine_eq_sail_to_end_from_image64 h img tohost heven n hn hr hd

/-- **The logging run runs as Sail to the program's end, when the class check passes.** -/
theorem selectEngine_logRun_eq_sail_to_end_from_image64_class {name : String} {b : AnyEngine RefState}
    (h : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62)
    (hc : Class_Check.classOKP n (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 = true)
    (emit : String → IO Unit) (w : Void IO.RealWorld) (r : (b.σ × LIFT.Stop × Nat) × Counters)
    (w' : Void IO.RealWorld) (hl : b.engine.logRun emit (b.engine.load img tohost) n w = .ok r w')
    (hd : r.1.2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (b.engine.view r.1.1).1.htif.exit_code :=
  selectEngine_logRun_eq_sail_to_end_from_image64 h img tohost heven n hn (classOKP_image_runOK img tohost n hc) emit w
    r w' hl hd

end LIFTRV64Sail.Sail_Bridge
