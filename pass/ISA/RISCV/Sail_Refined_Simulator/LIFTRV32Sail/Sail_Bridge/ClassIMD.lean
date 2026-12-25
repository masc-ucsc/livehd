/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: device accesses in the step and run theorems, to the program's end

Milestone M4's first slice put M into the step and run theorems (`ClassIM.lean`). This one adds the
loads and stores that succeed on a device (`DevOK`, `Device.lean`: LW and SW at a register of the
CLINT or of HTIF's window), and with them the program's end: the store to `tohost` that sets HTIF's
`done` and `exit_code`.

- **The step** `StepD`: `StepIM` with the memory side widened (`MemSideD`: a load or store is `MemOK`
  or `DevOK`). Its execute lemma is `exec_classIMD` (`exec_classIM`, or G2's route widened to the
  devices, `exec_dev`); a decoded load at a device is LW, never the RV64 LWU (`decode_loadOK`). It is
  `StepOK` (`StepD.toStepOK`): the step lemma is `try_step_eq_classIMD`.
- **Steps that write HTIF.** A device store may write `tohost`, so `StepSound` (HTIF left alone) does
  not hold; `StepRun` (HTIF still running after the step, `Run.lean`) does for `StepDR`: a `StepD` step
  after which `done` is still false. `ClassIMDRun` (`RunOf StepDR`) is a run of such steps: the run,
  engine and end-to-end theorems apply (`arch_eq_sail_on_classIMD`, ..., `lift_eq_sail_from_image_classIMD`).
  A ClassI-and-M run from a running HTIF is one (`ClassIMRun.toClassIMDRun`).
- **The program's end.** `ClassIMDEnd n p` (`RunEnd StepDR StepDE`): `n` steps of `StepDR`, then a
  `StepD` step that sets `done` (`StepDE`). The theorems to the end (`RunEnd.lean`) give, from a program
  image: Sail's own `loop ()` returns, `lift_run`'s engine stops with `.done` after the same steps, in
  `RV32_Arch_Model`'s machine related to Sail's final state (before the driver's last clock tick, which Sail's loop
  does not make after the end), with Sail's exit code (`lift_eq_sail_to_end_from_image_classIMD`,
  `lift_exit_eq_sail_to_end_classIMD`).

Nothing here is proved twice: each theorem below is a few lines on top of the generic ones.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ClassIM
import LIFTRV32Sail.Sail_Bridge.ISemSailDev
import LIFTRV32Sail.Sail_Bridge.RunEnd

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT

section Step

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## The decoder never makes LWU -/

/-- What `decode_loadOK` says of one decoded instruction: a load is not the RV64 LWU. -/
def loadOK : RV32_Arch_Model.Instr → Prop
  | .LOAD _ _ _ u w => ¬ (u = true ∧ w = 4)
  | _ => True

theorem decode_loadOK (a : RV32_Arch_Model.Machine) (w : BitVec 32) : loadOK (RV32_Arch_Model.ext_decode a w) := by
  unfold RV32_Arch_Model.ext_decode
  simp only []
  repeat' split
  all_goals simp only [loadOK]
  all_goals first | trivial | decide

/-- **A decoded load is never LWU** (`LOAD _ _ _ true 4`, RV64 only), so every decoded load has an
`ISem` row. -/
theorem decode_not_LWU {w : BitVec 32} : ∀ imm rs1 rd, RV32_Arch_Model.ext_decode a w ≠ .LOAD imm rs1 rd true 4 := by
  intro imm rs1 rd he
  have := decode_loadOK a w
  rw [he] at this
  exact this ⟨rfl, rfl⟩

/-! ## `RV32_Arch_Model` at a device -/

theorem arch_vmem_read_dev {rs : BitVec 5} {off : BitVec 32} {w : Nat} (hm : DevOK a (RV32_Arch_Model.rX_bits a rs + off) w) :
    RV32_Arch_Model.vmem_read a rs off w .Read = .Ok (devRead a (RV32_Arch_Model.rX_bits a rs + off) w) := by
  obtain rfl := hm.width
  have hr : RV32_Arch_Model.within_mmio_readable a ((RV32_Arch_Model.rX_bits a rs + off).zeroExtend 34) 4 = true := hm.mmio
  simp only [RV32_Arch_Model.vmem_read, RV32_Arch_Model.ext_data_get_addr, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hm.aligned, arch_translateAddr, RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hr, hm.read_ok]
  rfl

theorem arch_vmem_write_dev {rs : BitVec 5} {off : BitVec 32} {w : Nat} (hm : DevOK a (RV32_Arch_Model.rX_bits a rs + off) w)
    (d : BitVec (8 * w)) :
    RV32_Arch_Model.vmem_write a rs off w d .Write = (.Ok true, (RV32_Arch_Model.mmio_write a ((RV32_Arch_Model.rX_bits a rs + off).zeroExtend 34) w d).2) := by
  obtain rfl := hm.width
  have hw : RV32_Arch_Model.within_mmio_writable a ((RV32_Arch_Model.rX_bits a rs + off).zeroExtend 34) 4 = true := hm.mmio_w
  have hv := hm.write_ok d
  simp only [RV32_Arch_Model.vmem_write, RV32_Arch_Model.ext_data_get_addr, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hm.aligned, RV32_Arch_Model.vmem_write_addr, arch_translateAddr, RV32_Arch_Model.mem_write_value,
    RV32_Arch_Model.checked_mem_write, hw]
  rcases e : RV32_Arch_Model.mmio_write a ((RV32_Arch_Model.rX_bits a rs + off).zeroExtend 34) 4 d with ⟨r, m⟩
  rw [e] at hv
  simp only at hv
  subst hv
  rfl

/-- A device write changes only device registers: `nextPC` is untouched. -/
theorem mmio_write_nextPC (p : BitVec 34) (w : Nat) (d : BitVec (8 * w)) :
    (RV32_Arch_Model.mmio_write a p w d).2.nextPC = a.nextPC := by
  simp only [RV32_Arch_Model.mmio_write, RV32_Arch_Model.clint_store, RV32_Arch_Model.htif_store, RV32_Arch_Model.clint_dispatch, RV32_Arch_Model.Machine.setCsr]
  repeat' split
  all_goals rfl

/-- A load or store that succeeds on a device leaves `nextPC` alone (pc + 4 for the step). -/
theorem exec_dev_nextPC (i : RV32_Arch_Model.Instr) (hs : DevSide a i) : (RV32_Arch_Model.execute a i).2.nextPC = a.nextPC := by
  cases i with
  | LOAD imm rs1 rd u w =>
    simp only [DevSide] at hs
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD, arch_vmem_read_dev hs]
    rfl
  | STORE imm rs2 rs1 w =>
    simp only [DevSide] at hs
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE, arch_vmem_write_dev hs]
    exact mmio_write_nextPC _ _ _
  | _ => exact absurd hs (by simp [DevSide])

/-! ## The class with devices -/

/-- The memory side condition, widened: a load or store is `MemOK` (RAM) or `DevOK` (a device
register); nothing for the other instructions. -/
def MemSideD (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Instr → Prop
  | .LOAD imm rs1 _ _ w => MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨ DevOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | .STORE imm _ rs1 w => MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨ DevOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | _ => True

theorem MemSide.toMemSideD {i : RV32_Arch_Model.Instr} (hm : MemSide a i) : MemSideD a i := by
  revert hm; unfold MemSide MemSideD; cases i <;> simp only [] <;> intro hm <;> first | trivial | exact Or.inl hm

/-- The widened side condition of the instruction at the pc, on the machine it executes on. -/
theorem side_of_memD (hm : MemSideD a (instrAt a)) (hinv : Inv a) : ExecSideD (preExec a) (instrAt a) := by
  have hx : ∀ i, instrAt a = i → MemSideD a i → ExecSideD (preExec a) i := by
    intro i hi hm'
    cases i with
    | LOAD imm rs1 rd u w =>
      rcases hm' with hm' | hm'
      · left; have := side_of_mem (a := a) (by rw [hi]; exact hm') hinv; rwa [hi] at this
      · right; exact hm'.congr rfl
    | STORE imm rs2 rs1 w =>
      rcases hm' with hm' | hm'
      · left; have := side_of_mem (a := a) (by rw [hi]; exact hm') hinv; rwa [hi] at this
      · right; exact hm'.congr rfl
    | _ => left; have := side_of_mem (a := a) (by rw [hi]; trivial) hinv; rwa [hi] at this
  exact hx _ rfl hm

/-- **The execute lemma for ClassI, M and the device accesses**: `exec_classIM` on G2's side condition,
`exec_dev` on a load or store that succeeds on a device. -/
theorem exec_classIMD (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : classIM i = true) (hs : ExecSideD a i)
    (hu : ∀ imm rs1 rd, i ≠ .LOAD imm rs1 rd true 4) : ExecRel a s i := by
  rcases hs with hs | hs
  · exact exec_classIM h i hi hs
  · exact exec_dev h i hs hu

/-- **A ClassI, M or device step of `RV32_Arch_Model`**: no pending interrupt, a 32-bit instruction fetched from
RAM (`FetchOK`), a ClassI or M instruction, its memory access in RAM or at a device register
(`MemSideD`), and no trap (the instruction retires). -/
structure StepD (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  classIM : classIM (instrAt a) = true
  mem : MemSideD a (instrAt a)
  retire : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Retire_Success

/-- A ClassI-and-M step is a ClassI, M and device step. -/
theorem StepIM.toStepD (hs : StepIM a) : StepD a where
  intr := hs.intr
  fetch := hs.fetch
  classIM := hs.classIM
  mem := hs.mem.toMemSideD
  retire := hs.retire

theorem StepD.side (hs : StepD a) (hinv : Inv a) : ExecSideD (preExec a) (instrAt a) := side_of_memD hs.mem hinv

/-- `nextPC` is even when the instruction retires. -/
theorem StepD.nextPC_even (hs : StepD a) (hinv : Inv a) :
    (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC[0] = false := by
  have h4 : (preExec a).nextPC[0] = false := by
    show (a.pc + 4#32)[0] = false
    exact add_bit0 _ _ (by simpa using hinv.pc0) (by decide)
  rcases hs.side hinv with hx | hx
  · exact exec_nextPC_even_classIM _ hs.classIM hx h4
  · rw [exec_dev_nextPC _ hx]; exact h4

/-- A ClassI, M or device step is `StepOK`: its execute lemma is `exec_classIMD`. -/
theorem StepD.toStepOK (hs : StepD a) (hinv : Inv a) : StepOK a where
  intr := hs.intr
  fetch := hs.fetch
  retire := hs.retire
  exec := fun _ h => exec_classIMD h (instrAt a) hs.classIM (hs.side hinv) decode_not_LWU
  nextPC := hs.nextPC_even hinv

/-- `RV32_Arch_Model`'s step on a ClassI, M or device step. -/
theorem arch_try_step_classIMD (hs : StepD a) (hinv : Inv a) :
    RV32_Arch_Model.try_step a = .stepped false (stepResult a) :=
  arch_try_step_of (hs.toStepOK hinv) hinv

/-- **The step lemma for ClassI, M and the device accesses.** Under `Rel`, on such a step, Sail's
`try_step` succeeds (not waiting), its state holds `RV32_Arch_Model`'s next machine (for a device store, the
device's registers written: `mip`, `mtimecmp`, `mtime`, or HTIF's, `done` and `exit_code` included),
and the frame is kept. -/
theorem try_step_eq_classIMD (h : Rel a s) (hs : StepD a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepResult a) s' ∧ Frame s s' :=
  try_step_of h (hs.toStepOK h.inv) n

/-- A ClassI, M or device step after which HTIF still runs (it may write `tohost` or the CLINT). -/
def StepDR (a : RV32_Arch_Model.Machine) : Prop := StepD a ∧ (stepResult a).htif.done = false

/-- A ClassI, M or device step that ends the program: HTIF has signalled the end after it. -/
def StepDE (a : RV32_Arch_Model.Machine) : Prop := StepD a ∧ (stepResult a).htif.done = true

/-- Steps that keep HTIF running have what the run theorems use (`StepRun`). -/
theorem stepDR_run : StepRun StepDR where
  ok := fun hs hinv => hs.1.toStepOK hinv
  done := fun hs _ => hs.2

theorem stepDE_ok : ∀ {a : RV32_Arch_Model.Machine}, StepDE a → Inv a → StepOK a := fun hs hinv => hs.1.toStepOK hinv

end Step

/-! ## The run -/

/-- ClassI, M and device steps on `RV32_Arch_Model`'s run, HTIF running throughout: each of its first `n` driver
steps from `p` is a `StepD` step after which `done` is still false. A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassIMDRun : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunOf StepDR

/-- `RV32_Arch_Model`'s run to the program's end: `n` ClassI, M or device steps with HTIF running, then one that
sets HTIF's `done` (the store to `tohost`). A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassIMDEnd : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunEnd StepDR StepDE

/-- A ClassI-and-M run from a state related to Sail's, with HTIF running, is a ClassI, M and device run
(its steps never write HTIF). -/
theorem ClassIMRun.toClassIMDRun : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIMRun n (a, i) → ClassIMDRun n (a, i)
  | 0, _, _, _, _, _, _ => trivial
  | n + 1, a, i, s, h, hd, ⟨hs, hrest⟩ => by
    obtain ⟨s1, -, h1, -⟩ := loopBody_of stepIM_sound h hs hd i 0
    have hdrv := arch_driverStep_of stepIM_sound hs h.inv i
    have hd1 : (stepResult a).htif.done = false := by rw [stepResult_htif_classIM hs]; exact hd
    have hdp : (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1.htif.done =
        false := by
      split <;> simp only [tick_clock_htif, hd1]
    refine ⟨⟨hs.toStepD, hd1⟩, fun p hp => ?_⟩
    rw [hdrv] at hp
    cases hp
    exact ClassIMRun.toClassIMDRun n _ _ s1 h1 hdp (hrest _ hdrv)

/-- **`arch_eq_sail_on` ClassI, M and the device accesses.** If each of `RV32_Arch_Model`'s first `n` driver steps
from `(a, i)` is such a step with HTIF still running after it, `Rel a s` holds and HTIF has not
signalled the end, then `n` iterations of Sail's loop from `s` and `n` driver steps of `RV32_Arch_Model` end in
related states, with the same tick count, Sail's step number unchanged, the frame kept, and HTIF still
running. -/
theorem arch_eq_sail_on_classIMD : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIMDRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_run stepDR_run

/-- **Every engine with the contract equals Sail's model on ClassI, M and device steps** (HTIF
running): `engine_eq_sail_on_run` for `StepDR`. -/
theorem engine_eq_sail_on_classIMD {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassIMDRun n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_run stepDR_run E hE n m hm k s h hd hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on ClassI, M and device steps**
(HTIF running): `lift_eq_sail_from_image_run` for `StepDR`. -/
theorem lift_eq_sail_from_image_classIMD {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMDRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_run stepDR_run hsel img tohost heven n hc

/-! ## To the program's end -/

/-- **To the program's end, on ClassI, M and device steps.** If `RV32_Arch_Model`'s run from `(a, i)` is `n` such
steps with HTIF running, then one that sets `done`, and `Rel a s` holds with HTIF running: Sail's state
`s'` is related to `RV32_Arch_Model`'s machine after the last `try_step` (with `done`), `RV32_Arch_Model`'s `n + 1` driver
steps end in that machine after the driver's last step, and Sail's generated loop, given any fuel
beyond `n + 1`, ends in `s'`. -/
theorem arch_eq_sail_to_end_classIMD (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassIMDEnd n (a, i)) :
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧ Rel (stepResult a') s' ∧ (stepResult a').htif.done = true ∧
      Frame s s' ∧
      archRunN (n + 1) (a, i) =
        some (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a'), 0) else (stepResult a', i' + 1)) ∧
      ∀ r, loop.while_0 (n + 1 + r) (i, k) s = .ok (i', k) s' :=
  arch_eq_sail_to_end_run stepDR_run stepDE_ok n a i k s h hd hc

/-- **Sail's own `loop` returns at the program's end** (ClassI, M and device steps). -/
theorem sail_loop_to_end_classIMD (n : Nat) (hn : n + 1 ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassIMDEnd n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel (stepResult a') s' ∧ (stepResult a').htif.done = true ∧
      Frame s s' ∧ loop () s = .ok () s' :=
  sail_loop_to_end_run stepDR_run stepDE_ok n hn a s h hd hc

/-- **Every engine with the contract runs to the program's end with Sail** (ClassI, M and device
steps). -/
theorem engine_eq_sail_to_end_classIMD {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassIMDEnd n (E.view m)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧ Frame s s' ∧
      (∀ r, loop.while_0 (n + 1 + r) ((E.view m).2, k) s = .ok (i', k) s') ∧
      ∀ r, E.view (E.run m (n + 2 + r)).1 = (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run m (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_run stepDR_run stepDE_ok E hE n m hm k s h hd hc

/-- **From a program image, every engine with the contract runs to the program's end with Sail**
(ClassI, M and device steps). -/
theorem engine_eq_sail_to_end_from_image_classIMD {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMDEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, E.view (E.run (E.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run (E.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_from_image_run stepDR_run stepDE_ok E hE hl img tohost heven n hc

/-- **End to end, from a program image to the program's real end** (ClassI, M and device steps). If
`RV32_Arch_Model`'s run from the loaded image is `n` ClassI, M or device steps with HTIF running and then one that
sets HTIF's `done`, there are `RV32_Arch_Model`'s machine `a'` after that last step (`done`), its tick count `i'`
and Sail's state `s'` with `Rel a' s'` such that:
- Sail's start sequence and its generated loop, from the oracle's start state with the whole RAM
  filled, end in `s'` for any fuel beyond `n + 1`, and Sail's own `loop ()` returns in `s'` (when
  `n + 1 ≤ 2 ^ 62`);
- `lift_run engine:<name>` (the engine the selector returns), given any fuel beyond `n + 1`, stops
  because HTIF signalled the end (`.done`) after the same `n + 1` steps, its view `a'` after the
  driver's last step (`a'` itself, or `tick_clock a'` on every second step: Sail's loop does not tick
  the clock after the end). -/
theorem lift_eq_sail_to_end_from_image_classIMD {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMDEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  lift_eq_sail_to_end_from_image_run stepDR_run stepDE_ok hsel img tohost heven n hc

/-- **`lift_run`'s verdict is Sail's** (ClassI, M and device steps): Sail's own `loop ()` after the
start sequence returns in a state `s'` with `htif_done`; the selected engine stops with `.done` for any
fuel beyond `n + 1`, with Sail's `htif_exit_code` and `minstret`. -/
theorem lift_exit_eq_sail_to_end_classIMD {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMDEnd n (archStart img tohost)) :
    ∃ s', (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      s'.regs.get? Register.htif_done = some true ∧
      ∀ r, (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) ∧
        s'.regs.get? Register.htif_exit_code =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.htif.exit_code ∧
        s'.regs.get? Register.minstret =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.csr.minstret :=
  lift_exit_eq_sail_to_end_run stepDR_run stepDE_ok hsel img tohost heven n hc

end LIFTRV32Sail.Sail_Bridge
