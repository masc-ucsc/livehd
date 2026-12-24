/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: M in the step and run theorems (ClassI and M)

Until now the step and run theorems (`try_step_eq` to `lift_eq_sail_from_image`) took ClassI steps
only (`StepI`, `ClassIRun`). G2 proved `RV32_Arch_Model` = Sail on the `execute` of the 8 kinds of M (`exec_M`,
`ISemSailTerms.lean`). This module puts M into the whole chain: a run or a program made of ClassI and
M instructions is proved equal to Sail's model, step, run, engines and end to end.

- **The class** `classIM`: ClassI (`classI`) or one of the 8 kinds of M (`mKind`: MUL, MULH,
  MULHSU, MULHU, DIV, DIVU, REM, REMU). Its execute lemma `exec_classIM` is `exec_classI` on ClassI
  and `exec_M` on M. An M instruction writes only `rd`: `nextPC` stays `pc + 4` (`exec_M_nextPC`),
  nothing is stored and HTIF is untouched (`exec_M_htif`); its side condition `ExecSide` is `True`,
  and so is `MemSide`. Every M instruction the decoder makes is in the class (`decode_MUL_mKind`;
  `DIV` and `REM` by definition).
- **The step** `StepIM`: `StepI` with the class widened to `classIM` (no pending interrupt,
  `FetchOK`, `MemSide`, it retires). It is `StepOK` (`StepIM.toStepOK`), so the step lemma's
  generic form gives `try_step_eq_classIM` and `arch_try_step_classIM` (`Step.lean`), and the run
  theorems' generic form applies (`stepIM_sound : StepSound StepIM`, `Run.lean`).
- **The run** `ClassIMRun` (`RunOf StepIM`): each driver step is a `StepIM` step. Then
  `arch_eq_sail_on_classIM`, `sail_loop_on_classIM`, `engine_eq_sail_on_classIM` (every engine
  with the contract) and its instances `fastEngine_…`, `archEngine_…`, `fast_eq_sail_on_classIM`,
  and end to end `engine_eq_sail_from_image_classIM`, `lift_eq_sail_from_image_classIM`. Each
  statement is its ClassI theorem's with `StepI`/`ClassIRun` replaced by `StepIM`/`ClassIMRun`.
- A ClassI step is a ClassI-and-M step (`StepI.toStepIM`), and a ClassI run a ClassI-and-M run
  (`ClassIRun.toClassIMRun`): the new theorems contain the old ones. The ClassI theorems themselves
  are unchanged; they are the generic theorems' instances for `StepI`.

Nothing here is proved twice: every theorem below is a few lines on top of the generic step and run
theorems, and no proof unfolds `bind`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.EndToEnd
import LIFTRV32Sail.Sail_Bridge.ISemSailTerms

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT

section Step

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## The class and its execute facts -/

/-- **ClassI and M**: the base integer instructions of ClassI (`classI`) and the 8 kinds of M
(`mKind`: MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU). -/
def classIM (i : RV32_Arch_Model.Instr) : Bool := classI i || mKind i

theorem classI_classIM {i : RV32_Arch_Model.Instr} (hi : classI i = true) : classIM i = true := by
  simp [classIM, hi]

/-- An M instruction writes only its destination register: `nextPC` is unchanged. -/
theorem exec_M_nextPC (i : RV32_Arch_Model.Instr) (hi : mKind i = true) : (RV32_Arch_Model.execute a i).2.nextPC = a.nextPC := by
  match i, hi with
  | .MUL _ _ _ _, _ | .DIV _ _ _ _, _ | .REM _ _ _ _, _ => (simp only [RV32_Arch_Model.execute_eq_hand]; rfl)

/-- An M instruction stores nothing: HTIF is unchanged. -/
theorem exec_M_htif (i : RV32_Arch_Model.Instr) (hi : mKind i = true) : (RV32_Arch_Model.execute a i).2.htif = a.htif := by
  match i, hi with
  | .MUL _ _ _ _, _ | .DIV _ _ _ _, _ | .REM _ _ _ _, _ => (simp only [RV32_Arch_Model.execute_eq_hand]; rfl)

theorem mKind_of_classIM {i : RV32_Arch_Model.Instr} (hi : classIM i = true) (hc : classI i = false) : mKind i = true := by
  simpa [classIM, hc] using hi

/-- **The execute lemma for ClassI and M**: `exec_classI` (M2.4) on ClassI, `exec_M` (G2) on M,
which needs no side condition. -/
theorem exec_classIM (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : classIM i = true) (hs : ExecSide a i) :
    ExecRel a s i := by
  cases hc : classI i
  · exact exec_M h i (mKind_of_classIM hi hc)
  · exact exec_classI h i hc hs

/-- A ClassI or M instruction that retires leaves `nextPC` even when it was even. -/
theorem exec_nextPC_even_classIM (i : RV32_Arch_Model.Instr) (hi : classIM i = true) (hs : ExecSide a i)
    (hn : a.nextPC[0] = false) : (RV32_Arch_Model.execute a i).2.nextPC[0] = false := by
  cases hc : classI i
  · rw [exec_M_nextPC i (mKind_of_classIM hi hc)]; exact hn
  · exact exec_nextPC_even i hc hs hn

/-- A ClassI or M instruction leaves the HTIF state alone (its store, if any, is to RAM). -/
theorem exec_htif_classIM (i : RV32_Arch_Model.Instr) (hi : classIM i = true) (hs : MemSide a i) :
    (RV32_Arch_Model.execute a i).2.htif = a.htif := by
  cases hc : classI i
  · exact exec_M_htif i (mKind_of_classIM hi hc)
  · exact exec_htif i hc hs

/-- What `decode_MUL_mKind` says of one decoded instruction. -/
def mulOK : RV32_Arch_Model.Instr → Prop
  | .MUL rs2 rs1 rd op => mKind (.MUL rs2 rs1 rd op) = true
  | _ => True

theorem decode_mulOK (a : RV32_Arch_Model.Machine) (w : BitVec 32) : mulOK (RV32_Arch_Model.ext_decode a w) := by
  unfold RV32_Arch_Model.ext_decode
  simp only []
  repeat' split
  all_goals simp only [mulOK]
  all_goals first | trivial | (unfold RV32_Arch_Model.encdec_mul_op_backwards; split <;> rfl)

/-- **Every M instruction the decoder makes is in the class.** A decoded `MUL` has one of the four
`mul_op`s of M's encodings (`RV32_Arch_Model.encdec_mul_op_backwards`), so it is one of `mKind`'s kinds; every
`DIV` and `REM` is one by definition. -/
theorem decode_MUL_mKind {w : BitVec 32} {rs2 rs1 rd : RV32_Arch_Model.regidx} {op : RV32_Arch_Model.mul_op}
    (h : RV32_Arch_Model.ext_decode a w = .MUL rs2 rs1 rd op) : mKind (.MUL rs2 rs1 rd op) = true := by
  have := decode_mulOK a w
  rw [h] at this
  exact this

/-! ## A step of ClassI and M -/

/-- **A ClassI or M step of `RV32_Arch_Model`**: `StepI` with the class widened to `classIM`. No pending
interrupt, a 32-bit instruction fetched from RAM (`FetchOK`), a ClassI or M instruction, its memory
access in RAM outside the devices (`MemSide`; nothing for M), and no trap (the instruction
retires). -/
structure StepIM (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  classIM : classIM (instrAt a) = true
  mem : MemSide a (instrAt a)
  retire : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Retire_Success

/-- A ClassI step is a ClassI-and-M step. -/
theorem StepI.toStepIM (hs : StepI a) : StepIM a where
  intr := hs.intr
  fetch := hs.fetch
  classIM := classI_classIM hs.classI
  mem := hs.mem
  retire := hs.retire

theorem StepIM.side (hs : StepIM a) (hinv : Inv a) : ExecSide (preExec a) (instrAt a) :=
  side_of_mem hs.mem hinv

/-- `nextPC` is even when the ClassI or M instruction retires. -/
theorem StepIM.nextPC_even (hs : StepIM a) (hinv : Inv a) :
    (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC[0] = false := by
  apply exec_nextPC_even_classIM _ hs.classIM (hs.side hinv)
  show (a.pc + 4#32)[0] = false
  exact add_bit0 _ _ (by simpa using hinv.pc0) (by decide)

/-- A ClassI-and-M step is `StepOK`: its execute lemma is `exec_classIM`. -/
theorem StepIM.toStepOK (hs : StepIM a) (hinv : Inv a) : StepOK a where
  intr := hs.intr
  fetch := hs.fetch
  retire := hs.retire
  exec := fun _ h => exec_classIM h (instrAt a) hs.classIM (hs.side hinv)
  nextPC := hs.nextPC_even hinv

/-- `RV32_Arch_Model`'s step on a ClassI or M step. -/
theorem arch_try_step_classIM (hs : StepIM a) (hinv : Inv a) :
    RV32_Arch_Model.try_step a = .stepped false (stepResult a) :=
  arch_try_step_of (hs.toStepOK hinv) hinv

/-- **The step lemma for ClassI and M.** Under `Rel`, on a ClassI or M step, Sail's `try_step`
succeeds (not waiting), its state holds `RV32_Arch_Model`'s next machine, and the frame is kept. -/
theorem try_step_eq_classIM (h : Rel a s) (hs : StepIM a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepResult a) s' ∧ Frame s s' :=
  try_step_of h (hs.toStepOK h.inv) n

theorem stepResult_htif_classIM (hs : StepIM a) : (stepResult a).htif = a.htif :=
  stepResult_htif_of (exec_htif_classIM (a := preExec a) (instrAt a) hs.classIM hs.mem.preExec)

/-- ClassI-and-M steps have what the run theorems use. -/
theorem stepIM_sound : StepSound StepIM where
  ok := fun hs hinv => hs.toStepOK hinv
  htif := stepResult_htif_classIM

end Step

/-! ## The run -/

/-- ClassI and M on `RV32_Arch_Model`'s run: each of its first `n` driver steps from `p` is a ClassI or M step
(`StepIM`). A predicate on `RV32_Arch_Model` alone: `ClassIRun` with `StepIM` for `StepI`. -/
abbrev ClassIMRun : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunOf StepIM

/-- A ClassI run is a ClassI-and-M run. -/
theorem ClassIRun.toClassIMRun {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassIRun n p) : ClassIMRun n p :=
  RunOf.mono StepI.toStepIM hc.runOf

/-- **`arch_eq_sail_on` ClassI and M.** If each of `RV32_Arch_Model`'s first `n` driver steps from `(a, i)` is a
ClassI or M step, `Rel a s` holds and HTIF has not signalled the end, then `n` iterations of Sail's
loop from `s` (`loop.while_0 n`, the loop variables `(i, k)`) and `n` driver steps of `RV32_Arch_Model` end in
related states, with the same tick count, Sail's step number unchanged, the frame kept, and HTIF
still running. -/
theorem arch_eq_sail_on_classIM : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIMRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_of stepIM_sound

/-- **Sail's `loop` on ClassI and M.** Sail's own top-level `loop`, run from a state `s` related to
`a` with HTIF running, starts with `n ≤ 2 ^ 62` iterations that follow `n` ClassI or M driver steps
of `RV32_Arch_Model` from `(a, 0)`: it is then in a state `s'` related to `RV32_Arch_Model`'s, with the frame kept, and
continues with the rest of its fuel from the loop variables `(i', 0)`. -/
theorem sail_loop_on_classIM (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassIMRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_of stepIM_sound n hn a s h hd hc

/-! ## The engines -/

/-- **Every engine with the contract equals Sail's model on ClassI and M.** Let `E` be a RISC-V
engine with the contract (`E.SoundWith archRef Inv`), and `m` a state of it with the invariant,
whose view `Rel` relates to Sail's state `s`, with HTIF still running. If each of `RV32_Arch_Model`'s first `n`
driver steps from that view is a ClassI or M step, then `n` iterations of Sail's loop from `s` end
in a state `s'` related to the view of `n` steps of `E`, with the same tick count, Sail's step number
unchanged and the frame kept; and `E` ran all `n` steps. -/
theorem engine_eq_sail_on_classIM {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassIMRun n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_of stepIM_sound E hE n m hm k s h hd hc

/-- The instance for the engine `fast` (what `lift_run` runs by default). -/
theorem fastEngine_eq_sail_on_classIM (n : Nat) (m : Fast_Engine.M) (hm : Fast_Arch_Proof.Inv m) (k : Nat) (s : St)
    (h : Rel (Fast_Engine.view m).1 s) (hd : (Fast_Engine.view m).1.htif.done = false)
    (hc : ClassIMRun n (Fast_Engine.view m)) :
    ∃ s', loop.while_0 n ((Fast_Engine.view m).2, k) s =
        EStateM.Result.ok ((Fast_Engine.view (fastEngine.run m n).1).2, k) s' ∧
      Rel (Fast_Engine.view (fastEngine.run m n).1).1 s' ∧ Frame s s' ∧ (fastEngine.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_classIM fastEngine fastEngine_sound n m hm k s h hd hc

/-- The instance for the engine `arch` (`lift_run engine:arch`): its state is the page table of the bytes
written and `RV32_Arch_Model`'s machine, seen through `archView`, with no invariant. -/
theorem archEngine_eq_sail_on_classIM (n : Nat) (a : ArchState) (k : Nat) (s : St)
    (h : Rel (archView a).1 s) (hd : (archView a).1.htif.done = false) (hc : ClassIMRun n (archView a)) :
    ∃ s', loop.while_0 n ((archView a).2, k) s = EStateM.Result.ok ((archView (archEngine.run a n).1).2, k) s' ∧
      Rel (archView (archEngine.run a n).1).1 s' ∧ Frame s s' ∧ (archEngine.run a n).2 = (.fuel, 0) :=
  engine_eq_sail_on_classIM archEngine archEngine_sound n a trivial k s h hd hc

/-- **`Fast_Engine` equals Sail's model on ClassI and M** (on `Fast_Engine.runN`): `engine_eq_sail_on_classIM`
for the engine `fast`. Let `m` be a state of the simulator `Fast_Engine` (with its invariant) whose view
`Rel` relates to Sail's state `s`, with HTIF still running. If each of `RV32_Arch_Model`'s first `n` driver
steps from that view is a ClassI or M step, then `n` iterations of Sail's loop from `s` end in a
state `s'` related to the view of `n` steps of `Fast_Engine`, with the same tick count, Sail's step number
unchanged and the frame kept; and `Fast_Engine` ran all `n` steps. -/
theorem fast_eq_sail_on_classIM (n : Nat) (m : Fast_Engine.M) (hm : Fast_Arch_Proof.Inv m) (k : Nat) (s : St)
    (h : Rel (Fast_Engine.view m).1 s) (hd : (Fast_Engine.view m).1.htif.done = false)
    (hc : ClassIMRun n (Fast_Engine.view m)) :
    ∃ s', loop.while_0 n ((Fast_Engine.view m).2, k) s = EStateM.Result.ok ((Fast_Engine.view (Fast_Engine.runN n m).1).2, k) s' ∧
      Rel (Fast_Engine.view (Fast_Engine.runN n m).1).1 s' ∧ Frame s s' ∧ (Fast_Engine.runN n m).2 = (.fuel, 0) := by
  have := fastEngine_eq_sail_on_classIM n m hm k s h hd hc
  rwa [fastEngine_run] at this

/-! ## End to end, from a program image -/

/-- **From a program image, an engine with the contract equals Sail's model on ClassI and M.** Let
`E` be an engine with the contract whose loaded state has its invariant. Load the image (entry
even, HTIF at `tohost`). If each of `RV32_Arch_Model`'s first `n` driver steps from `archStart img tohost` is a
ClassI or M step, then:
- Sail's start sequence followed by `n` iterations of its generated loop, from the oracle's start
  state with the whole RAM filled, succeeds and ends in a state `s'` related by `Rel` to the view of
  `n` steps of `E` from the loaded image, with the same tick count;
- `E` ran all `n` steps;
- Sail's own `loop`, after the start sequence, passes through `s'` and goes on with the rest of its
  fuel, when `n ≤ 2 ^ 62`. -/
theorem engine_eq_sail_from_image_classIM {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((E.view (E.run (E.load img tohost) n).1).2, 0) s' ∧
      Rel (E.view (E.run (E.load img tohost) n).1).1 s' ∧
      (E.run (E.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((E.view (E.run (E.load img tohost) n).1).2, 0) >>= fun _ => pure ()) s') :=
  engine_eq_sail_from_image_of stepIM_sound E hE hl img tohost heven n hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on ClassI and M**: the
engine the selector returns, loaded from the image, and Sail's start sequence followed by its
generated loop end in related states after `n` ClassI or M steps (`engine_eq_sail_from_image_classIM`
for the selected engine; the loader's assumption is discharged, `selectEngine_loaded`). -/
theorem lift_eq_sail_from_image_classIM {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_of stepIM_sound hsel img tohost heven n hc

end LIFTRV32Sail.Sail_Bridge
