/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: a compressed parcel with C off (milestone M3b)

With C off (`misa.C` = 0, so Zca is off), a fetched word whose low two bits are not 0b11 is a
compressed parcel all the same: the fetch reads one 16-bit parcel (`fetchHalf`). Neither model executes
it. `RV32_Arch_Model.run_hart_active` returns `Illegal_Instruction` with the parcel zero-extended as the
instruction's bits; so does Sail's (its decoder gives `C_ILLEGAL`, `DecodeCmp.lean`, and it does not run
it). Both then enter the trap with the parcel in `mtval` (`handle_exception`), and `tick_pc` moves the
pc to the trap vector. `minstret` is not counted.

This module proves that both models take that step alike:
- `arch_fetchCOff`, `Rel.fetchCOff`: the fetch of the parcel, with C off and the pc a multiple of 4;
- `arch_try_step_cOff`, `try_step_cOff`: `RV32_Arch_Model.try_step` and Sail's `try_step` on it, ending in
  `cOffResult a`;
- **`StepCOff a`**, the step class (no pending interrupt, a compressed parcel fetched from RAM, C off,
  pc bit 1 clear), and `StepCOff.agree : StepAgree a`.

It also joins the class to ClassSIC (`StepSICCOff`: a ClassSIC step or a C-off step), with the run
theorem `arch_eq_sail_on_classSICCOff` and Sail's `loop` (`sail_loop_on_classSICCOff`), instances of
`arch_eq_sail_on_any` and `sail_loop_on_any`. Every ClassSIC run is one (`ClassSICRun.toClassSICCOffRun`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ClassSIC

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## The fetch of a compressed parcel with C off -/

/-- `RV32_Arch_Model.fetch` on a compressed parcel from RAM, with C off and the pc a multiple of 4: the
parcel. -/
theorem arch_fetchCOff (hf : FetchOKC a) (h0 : a.pc[0] = false) (h1 : a.pc[1] = false) :
    RV32_Arch_Model.fetch a = .F_RVC (fetchHalf a) := by
  have hz0 : (a.pc.zeroExtend 34).toNat = a.pc.toNat := by simp; omega
  have hp0 := phys_of_ram (a.pc.zeroExtend 34) 2 (by omega) (fun k hk => by rw [hz0]; exact hf.ram k (by omega))
  have hc : (RV32_Arch_Model.access a.pc 0 != 0#1 || (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca)) = false := by
    simp [RV32_Arch_Model.access, h0, h1]
  unfold RV32_Arch_Model.fetch
  rw [hc]
  simp only [arch_translateAddr, RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hf.mmio_lo, hp0,
    RV32_Arch_Model.phys_mem_read, RV32_Arch_Model.read_ram, hz0, Bool.false_eq_true, ite_false, ite_true]
  have hw := hf.word
  unfold fetchHalf at hw
  rw [hw]; rfl

/-- **Sail's `fetch` on a compressed parcel from RAM**, with C off and the pc a multiple of 4: the
parcel, state kept. -/
theorem Rel.fetchCOff (h : Rel a s) (hf : FetchOKC a) (hz : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = false)
    (h1 : a.pc[1] = false) :
    LeanRV32IMC.Functions.fetch () s = EStateM.Result.ok (FetchResult.F_RVC (fetchHalf a)) s := by
  have h0 := h.inv.pc0
  have hz0 : (a.pc.zeroExtend 34).toNat = a.pc.toNat := by simp; omega
  have hp0 := phys_of_ram (a.pc.zeroExtend 34) 2 (by omega) (fun k hk => by rw [hz0]; exact hf.ram k (by omega))
  have hr0 := h.mem_read (AccessType.InstructionFetch ()) (a.pc.zeroExtend 34) 2 hf.mmio_lo hp0
    (fun k hk => by rw [hz0]; exact hf.ram k (by omega))
  rw [hz0] at hr0
  have hcz := h.cE_Zca
  rw [hz] at hcz
  have h0' : a.pc[0] = false := by simpa using h0
  have hw := hf.word
  unfold fetchHalf at hw
  have hw' : isRVC (RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat) = true := hw
  sail_simp [LeanRV32IMC.Functions.fetch, get_config_rvfi, ext_fetch_check_pc, h.readReg .PC _ rfl, hcz,
    h.translateAddr, hr0, hw', fetchHalf, h0', h1]

/-! ## The step -/

/-- **A compressed parcel run with C off**: no pending interrupt, a compressed parcel fetched from RAM
(`FetchOKC`: the two bytes at the pc in RAM and not a device's, the parcel's low two bits not 0b11), C
off (Zca), and bit 1 of the pc clear (with C off, a pc with bit 1 set fails to fetch instead). -/
structure StepCOff (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOKC a
  zca : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = false
  pc1 : a.pc[1] = false

/-- The machine after a compressed parcel with C off: the trap entered from the machine after
`minstret_increment` is set, with the parcel zero-extended as `mtval`, then `tick_pc`; `minstret` is not
counted. -/
def cOffResult (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception (withInc a) ((fetchHalf a).zeroExtend 32) .E_Illegal_Instr)

/-- `RV32_Arch_Model`'s step on a compressed parcel with C off. -/
theorem arch_try_step_cOff (hs : StepCOff a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (cOffResult a) := by
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf : RV32_Arch_Model.fetch (withInc a) = .F_RVC (fetchHalf a) :=
    arch_fetchCOff (hs.fetch.congr rfl rfl rfl) (by show a.pc[0] = false; simpa using hinv.pc0) hs.pc1
  have hz : RV32_Arch_Model.currentlyEnabled (withInc a) .Ext_Zca = false := hs.zca
  unfold cOffResult RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active
  simp only [withInc] at hint hf hz
  simp only [hint, hf, hz, Bool.false_eq_true, ite_false]
  rfl

/-- Sail's `run_hart_active` on a compressed parcel with C off, after `minstret_increment` is set:
`Illegal_Instruction` with the parcel zero-extended, state kept. -/
theorem run_hart_active_cOff (h : Rel (withInc a) s) (hint : RV32_Arch_Model.dispatchInterrupt a a.priv = none)
    (hf : FetchOKC a) (hz : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = false) (h1 : a.pc[1] = false) (n : Nat) :
    run_hart_active n s =
      EStateM.Result.ok (Step.Step_Execute (ExecutionResult.Illegal_Instruction (), zero_extend (fetchHalf a))) s := by
  have hf' : FetchOKC (withInc a) := hf.congr rfl rfl rfl
  have hz' : RV32_Arch_Model.currentlyEnabled (withInc a) .Ext_Zca = false := hz
  have hint' : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hint
  have hdec := ext_decode_compressed_eq h (fetchHalf a)
  rw [hz'] at hdec
  simp only [Bool.false_eq_true, ite_false] at hdec
  have hfh : fetchHalf (withInc a) = fetchHalf a := rfl
  have hd := h.dispatchInterrupt
  rw [hint'] at hd
  have hcz := h.cE_Zca
  rw [hz'] at hcz
  have hzb : ((0#1 : BitVec 1) == 1#1) = false := by decide
  sail_rw [run_hart_active, hzb, Bool.false_and, h.readReg .cur_privilege _ rfl, hd, h.fetchCOff hf' hz' h1,
    ext_fetch_hook, sail_instr_announce, hdec, get_config_print_instr, is_landing_pad_expected,
    h.readReg .elp _ rfl, landing_pad_bits_backwards, h.readReg .PC _ rfl, hcz, hfh, Option.map_none]

/-- **The step lemma for a compressed parcel with C off.** Under `Rel`, Sail's `try_step` succeeds (not
waiting): its `run_hart_active` returns `Illegal_Instruction`, its trap entry has the parcel zero-extended
as `mtval`, as `RV32_Arch_Model`'s, and its state holds `cOffResult a`; the frame is kept. -/
theorem try_step_cOff (h : Rel a s) (hs : StepCOff a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (cOffResult a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  have hrun := run_hart_active_cOff h1 hs.intr hs.fetch hs.zca hs.pc1 n
  obtain ⟨s3, hexc, h3, hf3⟩ := h1.handle_exception ((fetchHalf a).zeroExtend 32) .E_Illegal_Instr
  have hexc' : LeanRV32IMC.Functions.handle_exception ((fetchHalf a).zeroExtend 32)
      (ExceptionType.E_Illegal_Instr ()) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) =
      .ok () s3 := hexc
  have h4 := h3.tickPC (handle_exception_nextPC_even _ ((fetchHalf a).zeroExtend 32) .E_Illegal_Instr)
  unfold cOffResult
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf3).trans
    (Frame.setModeled _ .PC _ (by simp))⟩
  have hz : (zero_extend (m := 32) (zero_extend (m := 32) (fetchHalf a)) : BitVec 32) = (fetchHalf a).zeroExtend 32 := by
    simp [zero_extend, Sail.BitVec.zeroExtend]
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, hrun, hz, hexc', h3.readReg .hart_state _ rfl,
    LeanRV32IMC.Functions.tick_pc, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl, pc_write_callback,
    h4.readReg .minstret_increment _ rfl, Bool.false_and, ext_post_step_hook]

theorem stepNext_cOff (hs : StepCOff a) (hinv : Inv a) : stepNext a = cOffResult a := by
  simp only [stepNext, arch_try_step_cOff hs hinv]

/-- **`RV32_Arch_Model` and Sail agree on a compressed parcel with C off** (`StepAgree`). -/
theorem StepCOff.agree (hs : StepCOff a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_cOff hs hinv]; exact arch_try_step_cOff hs hinv
  sail := fun _ h n => by rw [stepNext_cOff hs hinv]; exact try_step_cOff h hs n

/-- A compressed parcel with C off leaves HTIF alone: the trap entry and `tick_pc` do not write it. -/
theorem cOffResult_htif : (cOffResult a).htif = a.htif := by
  simp only [cOffResult, RV32_Arch_Model.tick_pc, RV32_Arch_Model.handle_exception, RV32_Arch_Model.exception_handler,
    RV32_Arch_Model.trap_handler, RV32_Arch_Model.set_next_pc]
  split <;> rfl

/-! ## The union with ClassSIC, and the run -/

/-- **A ClassSIC step or a compressed parcel with C off.** -/
def StepSICCOff (a : RV32_Arch_Model.Machine) : Prop := StepSIC a ∨ StepCOff a

/-- **`RV32_Arch_Model` and Sail agree on a `StepSICCOff` step.** -/
theorem StepSICCOff.agree (hs : StepSICCOff a) (hinv : Inv a) : StepAgree a := by
  rcases hs with hs | hs
  · exact hs.agree hinv
  · exact hs.agree hinv

/-- A `StepSICCOff` step after which HTIF still runs. -/
def StepSICCOffR (a : RV32_Arch_Model.Machine) : Prop := StepSICCOff a ∧ (stepNext a).htif.done = false

/-- `StepSICCOff` steps that keep HTIF running have what the run theorems use (`StepRunAny`). -/
theorem stepSICCOffR_run : StepRunAny StepSICCOffR where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ _ => hs.2

/-- `StepSICCOff` steps on `RV32_Arch_Model`'s run, HTIF running throughout. -/
abbrev ClassSICCOffRun : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunOf StepSICCOffR

/-- A ClassSIC run is a `ClassSICCOffRun`. -/
theorem ClassSICRun.toClassSICCOffRun {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassSICRun n p) :
    ClassSICCOffRun n p :=
  RunOf.mono (fun hs => ⟨Or.inl hs.1, hs.2⟩) hc

/-- **`arch_eq_sail_on` for ClassSIC steps and compressed parcels with C off** (HTIF running): `n`
iterations of Sail's loop and `n` driver steps of `RV32_Arch_Model` end in related states. -/
theorem arch_eq_sail_on_classSICCOff : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassSICCOffRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_any stepSICCOffR_run

/-- **Sail's `loop` on ClassSIC steps and compressed parcels with C off.** -/
theorem sail_loop_on_classSICCOff (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassSICCOffRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_any stepSICCOffR_run n hn a s h hd hc

end LIFTRV32Sail.Sail_Bridge
