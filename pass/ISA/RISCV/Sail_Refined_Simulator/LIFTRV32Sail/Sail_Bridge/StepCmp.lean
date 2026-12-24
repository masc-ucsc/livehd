/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: a step that runs a compressed instruction (milestone M4: C)

A compressed step fetches one 16-bit parcel (`fetchHalf`: the low half-word at the pc is `isRVC`),
decodes it (`ext_decode_compressed`) and, with Zca on, executes it with `nextPC = pc + 2`; its
instruction bits are the parcel zero-extended. Each part is `RV32_Arch_Model`'s under `Rel`:
- `Rel.fetchC`: Sail's `fetch` reads the one parcel from RAM (`FetchOKC`), as `RV32_Arch_Model.fetch`
  (`arch_fetchC`);
- the decoder: `ext_decode_compressed_eq` (`DecodeCmp.lean`);
- `execute`: the execute lemma of the instruction (`exec_C`, `ExecCmp.lean`).

`run_hart_active_execC` is Sail's `run_hart_active` on such a step, whatever `execute` returns. A
compressed instruction retires (`StepOKC`), traps with a value (`StepTrapC`: C.LW, C.SW, C.LWSP, C.SWSP
misaligned or faulting, and C.EBREAK) or is illegal (`StepIllegalC`: `C_ILLEGAL`, with the parcel
zero-extended as `mtval`), never anything else (`exec_C_result`); each case is a step on which `RV32_Arch_Model` and
Sail agree (`StepAgree`), as the 32-bit cases are (`Step.lean`, `Trap.lean`, `ClassS.lean`).

**`StepC a`**, a step of the class: no pending interrupt, a compressed parcel fetched from RAM, Zca on,
and the base instruction's memory access in RAM, at a device register, misaligned or faulting
(`MemSideT` on `expandC`). `StepC.agree`.
-/
import LIFTRV32Sail.Sail_Bridge.ExecCmp
import LIFTRV32Sail.Sail_Bridge.DecodeCmp
import LIFTRV32Sail.Fast_Arch_Proof.Frame

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## The compressed fetch -/

/-- The 16-bit parcel at the pc. -/
def fetchHalf (a : RV32_Arch_Model.Machine) : BitVec 16 := RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat

/-- A fetch of a compressed instruction from RAM: the two bytes at the pc are in RAM and not a
device's, and the parcel is compressed (`isRVC`). -/
structure FetchOKC (a : RV32_Arch_Model.Machine) : Prop where
  ram : ∀ k, k < 2 → inRAM a.plat (a.pc.toNat + k)
  mmio_lo : RV32_Arch_Model.within_mmio_readable a (a.pc.zeroExtend 34) 2 = false
  word : RV32_Arch_Model.isRVC (fetchHalf a) = true

theorem FetchOKC.congr {a a' : RV32_Arch_Model.Machine} (h : FetchOKC a) (hpc : a'.pc = a.pc) (hm : a'.mem = a.mem)
    (hh : a'.htif = a.htif) (hp : a'.plat = a.plat := by rfl) : FetchOKC a' where
  ram := by rw [hpc, hp]; exact h.ram
  mmio_lo := by
    have := h.mmio_lo
    unfold RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable at this ⊢
    rw [hpc, hh, hp]; exact this
  word := by unfold fetchHalf; rw [hpc, hm]; exact h.word

/-- `RV32_Arch_Model.fetch` on a compressed parcel from RAM, with Zca on. -/
theorem arch_fetchC (hf : FetchOKC a) (hz : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true) (h0 : a.pc[0] = false) :
    RV32_Arch_Model.fetch a = .F_RVC (fetchHalf a) := by
  have hz0 : (a.pc.zeroExtend 34).toNat = a.pc.toNat := by simp; omega
  have hp0 := phys_of_ram (a.pc.zeroExtend 34) 2 (by omega) (fun k hk => by rw [hz0]; exact hf.ram k (by omega))
  have hc : (RV32_Arch_Model.access a.pc 0 != 0#1 || (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca)) = false := by
    simp [RV32_Arch_Model.access, h0, hz]
  unfold RV32_Arch_Model.fetch
  rw [hc]
  simp only [arch_translateAddr, RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hf.mmio_lo, hp0,
    RV32_Arch_Model.phys_mem_read, RV32_Arch_Model.read_ram, hz0, Bool.false_eq_true, ite_false, ite_true]
  have hw := hf.word
  unfold fetchHalf at hw
  rw [hw]; rfl

/-- **Sail's `fetch` on a compressed parcel from RAM**, with Zca on: the parcel, state kept. -/
theorem Rel.fetchC (h : Rel a s) (hf : FetchOKC a) (hz : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true) :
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
    h.translateAddr, hr0, hw', fetchHalf, h0']

/-! ## The machine a compressed instruction executes on, and Sail's `run_hart_active` -/

/-- The machine `RV32_Arch_Model.try_step` executes a compressed instruction on: `minstret_increment` set,
`nextPC` the parcel after the pc. -/
abbrev preExecC (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine := RV32_Arch_Model.set_next_pc (withInc a) (a.pc + 2#32)

/-- The compressed instruction at the pc. -/
abbrev instrAtC (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Instr := RV32_Arch_Model.ext_decode_compressed (fetchHalf a)

/-- `RV32_Arch_Model`'s `run_hart_active` on a compressed step (no pending interrupt, a compressed parcel from
RAM, Zca on): the instruction's `execute` on `preExecC`, with the parcel zero-extended as its bits. -/
theorem arch_run_hart_activeC (hint : RV32_Arch_Model.dispatchInterrupt a a.priv = none) (hf : FetchOKC a)
    (hz : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true) (hinv : Inv a) :
    RV32_Arch_Model.run_hart_active (withInc a) =
      (.Step_Execute (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).1 ((fetchHalf a).zeroExtend 32),
        (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2) := by
  have hint' : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hint
  have hf' : RV32_Arch_Model.fetch (withInc a) = .F_RVC (fetchHalf a) :=
    arch_fetchC (hf.congr rfl rfl rfl) hz (by show a.pc[0] = false; simpa using hinv.pc0)
  have hz' : RV32_Arch_Model.currentlyEnabled (withInc a) .Ext_Zca = true := hz
  unfold RV32_Arch_Model.run_hart_active
  rw [hint', hf']
  dsimp only
  rw [hz']
  simp only [ite_true]
  split
  · rename_i h' he; exact absurd he (Fast_Arch_Proof.ext_decode_compressed_ne_unsupported _ h')
  · rfl

/-- **Sail's `run_hart_active` on a compressed step**, after `minstret_increment` is set, whatever
`execute` returns, from the execute lemma. -/
theorem run_hart_active_execC (h : Rel (withInc a) s) (hint : RV32_Arch_Model.dispatchInterrupt a a.priv = none)
    (hf : FetchOKC a) (hz : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true)
    (hx : ∀ s, Rel (preExecC a) s → ExecRel (preExecC a) s (instrAtC a)) (n : Nat) :
    ∃ s', run_hart_active n s =
        EStateM.Result.ok (Step.Step_Execute (resToSail (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).1,
          zero_extend (fetchHalf a))) s' ∧
      Rel (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2 s' ∧ Frame s s' := by
  have hf' : FetchOKC (withInc a) := hf.congr rfl rfl rfl
  have hz' : RV32_Arch_Model.currentlyEnabled (withInc a) .Ext_Zca = true := hz
  have hint' : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hint
  have hdec := ext_decode_compressed_eq h (fetchHalf a)
  rw [hz'] at hdec
  simp only [ite_true] at hdec
  have h2 : Rel (preExecC a) (s.setReg .nextPC (a.pc + 2#32)) := h.setNextPC _
  obtain ⟨s2, hx2, hr, hfr⟩ := hx _ h2
  have hfh : fetchHalf (withInc a) = fetchHalf a := rfl
  have hpc : (withInc a).pc = a.pc := rfl
  refine ⟨s2, ?_, hr, (Frame.setModeled s .nextPC _ (Or.inl rfl)).trans hfr⟩
  have hd := h.dispatchInterrupt
  rw [hint'] at hd
  have hcz := h.cE_Zca
  rw [hz'] at hcz
  have hzb : ((0#1 : BitVec 1) == 1#1) = false := by decide
  have h2' : BitVec.ofInt 32 2 = 2#32 := rfl
  sail_rw [run_hart_active, hzb, h2', Bool.false_and, h.readReg .cur_privilege _ rfl, hd, h.fetchC hf' hz',
    ext_fetch_hook, sail_instr_announce, hdec, get_config_print_instr, is_landing_pad_expected,
    h.readReg .elp _ rfl, landing_pad_bits_backwards, h.readReg .PC _ rfl, Sail.BitVec.addInt, hcz, hx2, hfh,
    hpc, Option.map_none]

/-! ## A compressed instruction that retires -/

/-- **A compressed step that retires**: no pending interrupt, a compressed parcel from RAM, Zca on, the
instruction retires, the execute lemma, and `nextPC` stays even. -/
structure StepOKC (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOKC a
  zca : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true
  retire : (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).1 = .Retire_Success
  exec : ∀ s, Rel (preExecC a) s → ExecRel (preExecC a) s (instrAtC a)
  nextPC : (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.nextPC[0] = false

/-- The machine after a compressed step that retires: the execute result, the pc moved to `nextPC`,
and `minstret` counted unless the counter is inhibited. -/
def stepResultC (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  let m := RV32_Arch_Model.tick_pc (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2
  if m.minstret_increment then m.setCsr { m.csr with minstret := m.csr.minstret + 1#64 } else m

/-- `RV32_Arch_Model`'s step on a compressed step that retires. -/
theorem arch_try_step_C_of (hs : StepOKC a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepResultC a) := by
  have hrun := arch_run_hart_activeC hs.intr hs.fetch hs.zca hinv
  have hret := hs.retire
  unfold stepResultC
  rcases hX : RV32_Arch_Model.execute (preExecC a) (instrAtC a) with ⟨r, m⟩
  rw [hX] at hret hrun
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step
  simp only [withInc] at hrun
  simp only [hrun]
  rfl

/-- **The step lemma for a compressed instruction that retires.** Under `Rel`, Sail's `try_step`
succeeds (not waiting), its state holds `stepResultC a`, and the frame is kept. -/
theorem try_step_C_of (h : Rel a s) (hs : StepOKC a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepResultC a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_execC h1 hs.intr hs.fetch hs.zca hs.exec n
  rw [hs.retire] at hrun
  have hn := hs.nextPC
  have h3 := h2.tickPC hn
  have hmi : (RV32_Arch_Model.tick_pc (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2).minstret_increment =
      (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.minstret_increment := rfl
  cases hinc : (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.minstret_increment
  · refine ⟨St.setReg s2 .PC (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.nextPC, ?_, ?_, ?_⟩
    · sail_simp [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl,
        h.should_inc_minstret, h1.readReg .hart_state _ rfl, hrun, resToSail, h2.readReg .hart_state _ rfl,
        hart_is_active, tick_pc, h2.readReg .nextPC _ rfl, h3.readReg .PC _ rfl, pc_write_callback,
        h3.readReg .minstret_increment _ rfl, hmi, hinc, get_config_rvfi, ext_post_step_hook]
    · simp only [stepResultC, hmi, hinc]; exact h3
    · exact ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
        (Frame.setModeled _ .PC _ (by simp))
  · have h4 := h3.setMinstret ((RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.csr.minstret + 1#64)
    refine ⟨(St.setReg s2 .PC (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.nextPC).setReg .minstret
      ((RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.csr.minstret + 1#64), ?_, ?_, ?_⟩
    · sail_simp [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl,
        h.should_inc_minstret, h1.readReg .hart_state _ rfl, hrun, resToSail, h2.readReg .hart_state _ rfl,
        hart_is_active, tick_pc, h2.readReg .nextPC _ rfl, h3.readReg .PC _ rfl, pc_write_callback,
        h3.readReg .minstret_increment _ rfl, hmi, hinc,
        h3.readReg .minstret (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.csr.minstret rfl, Sail.BitVec.addInt,
        get_config_rvfi, ext_post_step_hook]
    · simp only [stepResultC, hmi, hinc, ite_true]; exact h4
    · exact (((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
        (Frame.setModeled _ .PC _ (by simp))).trans (Frame.setModeled _ .minstret _ (by simp))

theorem stepNext_C_of (hs : StepOKC a) (hinv : Inv a) : stepNext a = stepResultC a := by
  simp only [stepNext, arch_try_step_C_of hs hinv]

/-- A compressed step that retires is one the run theorems can take. -/
theorem StepOKC.agree (hs : StepOKC a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_C_of hs hinv]; exact arch_try_step_C_of hs hinv
  sail := fun _ h n => by rw [stepNext_C_of hs hinv]; exact try_step_C_of h hs n

/-! ## A compressed instruction that traps with a value -/

/-- **A compressed step whose instruction traps with a value** (`Memory_Exception`: a misaligned or
faulting C.LW, C.SW, C.LWSP, C.SWSP; C.EBREAK). -/
structure StepTrapC (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOKC a
  zca : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true
  trap : ∃ v e, (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).1 = .Memory_Exception v e
  exec : ∀ s, Rel (preExecC a) s → ExecRel (preExecC a) s (instrAtC a)

/-- The machine after a compressed step whose instruction traps: the trap entered, then `tick_pc`;
`minstret` is not counted. -/
def trapResultC (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  match RV32_Arch_Model.execute (preExecC a) (instrAtC a) with
  | (.Memory_Exception v e, m) => RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception m v e)
  | (_, m) => RV32_Arch_Model.tick_pc m

theorem trapResultC_eq {v : BitVec 32} {e : RV32_Arch_Model.ExceptionType}
    (hret : (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).1 = .Memory_Exception v e) :
    trapResultC a = RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2 v e) := by
  unfold trapResultC
  rcases hX : RV32_Arch_Model.execute (preExecC a) (instrAtC a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  rfl

theorem arch_try_step_trapC (hs : StepTrapC a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (trapResultC a) := by
  have hrun := arch_run_hart_activeC hs.intr hs.fetch hs.zca hinv
  obtain ⟨v, e, hret⟩ := hs.trap
  rw [trapResultC_eq hret]
  rcases hX : RV32_Arch_Model.execute (preExecC a) (instrAtC a) with ⟨r, m⟩
  rw [hX] at hret hrun
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step
  simp only [withInc] at hrun
  simp only [hrun]
  rfl

/-- **The step lemma for a compressed instruction that traps.** Under `Rel`, Sail's `try_step`
succeeds (not waiting), its trap entry is `RV32_Arch_Model`'s, and its state holds `trapResultC a`. -/
theorem try_step_trapC (h : Rel a s) (hs : StepTrapC a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (trapResultC a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_execC h1 hs.intr hs.fetch hs.zca hs.exec n
  obtain ⟨v, e, hret⟩ := hs.trap
  rw [hret] at hrun
  obtain ⟨s3, hexc, h3, hf3⟩ := h2.handle_exception v e
  have h4 := h3.tickPC (handle_exception_nextPC_even _ v e)
  rw [trapResultC_eq hret]
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
    (hf3.trans (Frame.setModeled _ .PC _ (by simp)))⟩
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, hrun, resToSail, bits_of_virtaddr, hexc, h3.readReg .hart_state _ rfl,
    LeanRV32IMC.Functions.tick_pc, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl, pc_write_callback,
    h4.readReg .minstret_increment _ rfl, Bool.false_and, ext_post_step_hook]

theorem stepNext_trapC (hs : StepTrapC a) (hinv : Inv a) : stepNext a = trapResultC a := by
  simp only [stepNext, arch_try_step_trapC hs hinv]

/-- A compressed step whose instruction traps is one the run theorems can take. -/
theorem StepTrapC.agree (hs : StepTrapC a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_trapC hs hinv]; exact arch_try_step_trapC hs hinv
  sail := fun _ h n => by rw [stepNext_trapC hs hinv]; exact try_step_trapC h hs n

/-! ## An illegal compressed instruction -/

/-- **A compressed step whose instruction is illegal** (`C_ILLEGAL`). -/
structure StepIllegalC (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOKC a
  zca : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true
  illegal : (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).1 = .Illegal_Instruction
  exec : ∀ s, Rel (preExecC a) s → ExecRel (preExecC a) s (instrAtC a)

/-- The machine after an illegal compressed instruction: the trap entered with the parcel
zero-extended as `mtval`, then `tick_pc`; `minstret` is not counted. -/
def illegalResultC (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2 ((fetchHalf a).zeroExtend 32)
    .E_Illegal_Instr)

theorem arch_try_step_illegalC (hs : StepIllegalC a) (hinv : Inv a) :
    RV32_Arch_Model.try_step a = .stepped false (illegalResultC a) := by
  have hrun := arch_run_hart_activeC hs.intr hs.fetch hs.zca hinv
  have hret := hs.illegal
  unfold illegalResultC
  rcases hX : RV32_Arch_Model.execute (preExecC a) (instrAtC a) with ⟨r, m⟩
  rw [hX] at hret hrun
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step
  simp only [withInc] at hrun
  simp only [hrun]
  rfl

/-- **The step lemma for an illegal compressed instruction.** Under `Rel`, Sail's `try_step` succeeds
(not waiting): its `execute` returns `Illegal_Instruction`, its trap entry has the parcel zero-extended
as `mtval`, as `RV32_Arch_Model`'s, and its state holds `illegalResultC a`. -/
theorem try_step_illegalC (h : Rel a s) (hs : StepIllegalC a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (illegalResultC a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_execC h1 hs.intr hs.fetch hs.zca hs.exec n
  rw [hs.illegal] at hrun
  obtain ⟨s3, hexc, h3, hf3⟩ := h2.handle_exception ((fetchHalf a).zeroExtend 32) .E_Illegal_Instr
  have hexc' : LeanRV32IMC.Functions.handle_exception ((fetchHalf a).zeroExtend 32)
      (ExceptionType.E_Illegal_Instr ()) s2 = .ok () s3 := hexc
  have h4 := h3.tickPC (handle_exception_nextPC_even _ ((fetchHalf a).zeroExtend 32) .E_Illegal_Instr)
  unfold illegalResultC
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
    (hf3.trans (Frame.setModeled _ .PC _ (by simp)))⟩
  have hz : (zero_extend (m := 32) (zero_extend (m := 32) (fetchHalf a)) : BitVec 32) = (fetchHalf a).zeroExtend 32 := by
    simp [zero_extend, Sail.BitVec.zeroExtend]
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, hrun, resToSail, hz, hexc', h3.readReg .hart_state _ rfl,
    LeanRV32IMC.Functions.tick_pc, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl, pc_write_callback,
    h4.readReg .minstret_increment _ rfl, Bool.false_and, ext_post_step_hook]

theorem stepNext_illegalC (hs : StepIllegalC a) (hinv : Inv a) : stepNext a = illegalResultC a := by
  simp only [stepNext, arch_try_step_illegalC hs hinv]

/-- An illegal compressed instruction is a step the run theorems can take. -/
theorem StepIllegalC.agree (hs : StepIllegalC a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_illegalC hs hinv]; exact arch_try_step_illegalC hs hinv
  sail := fun _ h n => by rw [stepNext_illegalC hs hinv]; exact try_step_illegalC h hs n

/-! ## The compressed steps of the class -/

/-- A compressed instruction retires, traps with a value, or is illegal: its base instruction is ClassI
or M (retire or trap, `exec_result_classIM`), or C.NOP's FENCE.I (retire), C.EBREAK's EBREAK (a
breakpoint) or `C_ILLEGAL`'s ILLEGAL. -/
theorem exec_C_result (m : RV32_Arch_Model.Machine) (c : RV32_Arch_Model.Instr) (hc : RV32_Arch_Model.isC c = true) :
    (RV32_Arch_Model.execute m c).1 = .Retire_Success ∨ (∃ v e, (RV32_Arch_Model.execute m c).1 = .Memory_Exception v e) ∨
      (RV32_Arch_Model.execute m c).1 = .Illegal_Instruction := by
  rw [RV32_Arch_Model.execute_expandC]
  by_cases hm : classIM (RV32_Arch_Model.expandC c) = true
  · rcases exec_result_classIM (a := m) _ hm with hr | hr
    · exact .inl hr
    · exact .inr (.inl hr)
  · cases c
    all_goals first
      | (cases hc; done)
      | (exact absurd rfl hm)
      | (exact .inl rfl)
      | (exact .inr (.inl ⟨_, _, rfl⟩))
      | (exact .inr (.inr rfl))

/-- The jump and branch offsets of a compressed instruction's base instruction are even. -/
theorem expandC_offsetEven (c : RV32_Arch_Model.Instr) (hc : RV32_Arch_Model.isC c = true) : offsetEven (RV32_Arch_Model.expandC c) := by
  cases c
  all_goals first
    | (cases hc; done)
    | trivial
    | (simp only [offsetEven, RV32_Arch_Model.expandC, BitVec.getElem_signExtend]; simp [append_zero_bit0])

/-- The base instruction's side condition, on the machine it executes on, from its memory access
alone: its jump or branch offset is even, and so is the pc. -/
theorem side_of_memTC (hm : MemSideT a (RV32_Arch_Model.expandC (instrAtC a))) (hinv : Inv a) :
    ExecSideT (preExecC a) (RV32_Arch_Model.expandC (instrAtC a)) := by
  have he := expandC_offsetEven (instrAtC a) (Fast_Arch_Proof.isC_ext_decode_compressed _)
  generalize RV32_Arch_Model.expandC (instrAtC a) = i at hm he ⊢
  cases i with
  | LOAD imm rs1 rd u w =>
    rcases hm with hm | hm | hm | hm
    · left; left; exact hm.congr rfl
    · left; right; exact hm.congr rfl
    · right; left; exact hm
    · right; right; exact hm.congr rfl
  | STORE imm rs2 rs1 w =>
    rcases hm with hm | hm | hm | hm
    · left; left; exact hm.congr rfl
    · left; right; exact hm.congr rfl
    · right; left; exact hm
    · right; right; exact hm.congr rfl
  | JAL imm rd =>
    simp only [offsetEven] at he
    left; left
    show (a.pc + imm.signExtend 32)[0] = false
    apply add_bit0 _ _ (by simpa using hinv.pc0); simp [BitVec.getElem_signExtend, he]
  | BTYPE imm rs2 rs1 op =>
    simp only [offsetEven] at he
    left; left
    show (a.pc + imm.signExtend 32)[0] = false
    apply add_bit0 _ _ (by simpa using hinv.pc0); simp [BitVec.getElem_signExtend, he]
  | _ => left; left; trivial

/-- **A compressed step of the class** (milestone M4: C): no pending interrupt, a compressed parcel
fetched from RAM (`FetchOKC`), C on (Zca), and its base instruction's load or store in RAM, at a device
register, misaligned or faulting (`MemSideT`; nothing for the others). Every compressed instruction is
covered: it may retire, trap with a value or be illegal. -/
structure StepC (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOKC a
  zca : RV32_Arch_Model.currentlyEnabled a .Ext_Zca = true
  mem : MemSideT a (RV32_Arch_Model.expandC (instrAtC a))

theorem StepC.side (hs : StepC a) (hinv : Inv a) : ExecSideT (preExecC a) (RV32_Arch_Model.expandC (instrAtC a)) :=
  side_of_memTC hs.mem hinv

/-- The step's execute lemma (`exec_C`). -/
theorem StepC.exec (hs : StepC a) (hinv : Inv a) : ∀ s, Rel (preExecC a) s → ExecRel (preExecC a) s (instrAtC a) :=
  fun _ h => exec_C h _ (Fast_Arch_Proof.isC_ext_decode_compressed _) (hs.side hinv)

/-- `nextPC` is even when a compressed instruction retires (`pc + 2`, or a jump or branch target). -/
theorem StepC.nextPC_even (hs : StepC a) (hinv : Inv a)
    (hr : (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).1 = .Retire_Success) :
    (RV32_Arch_Model.execute (preExecC a) (instrAtC a)).2.nextPC[0] = false := by
  have h2 : (preExecC a).nextPC[0] = false := by
    show (a.pc + 2#32)[0] = false
    exact add_bit0 _ _ (by simpa using hinv.pc0) (by decide)
  have hcl := classS_expandC _ (Fast_Arch_Proof.isC_ext_decode_compressed (fetchHalf a))
  rw [RV32_Arch_Model.execute_expandC] at hr ⊢
  simp only [classS, Bool.or_eq_true] at hcl
  rcases hcl with hcl | hcl
  · rcases hs.side hinv with (hx | hx) | hx | hx
    · exact exec_nextPC_even_classIM _ hcl hx h2
    · rw [exec_dev_nextPC _ hx]; exact h2
    · obtain ⟨v, e, he⟩ := exec_mis_trap _ hx; rw [he] at hr; cases hr
    · obtain ⟨v, e, he⟩ := exec_fault_trap _ hx; rw [he] at hr; cases hr
  · exact exec_sys_nextPC_even _ hcl h2 hr

/-- **`RV32_Arch_Model` and Sail agree on a compressed step of the class**: it retires (`StepOKC`), traps with a
value (`StepTrapC`) or is illegal (`StepIllegalC`). -/
theorem StepC.agree (hs : StepC a) (hinv : Inv a) : StepAgree a := by
  have hx := hs.exec hinv
  rcases exec_C_result (preExecC a) (instrAtC a) (Fast_Arch_Proof.isC_ext_decode_compressed _) with hr | hr | hr
  · exact StepOKC.agree ⟨hs.intr, hs.fetch, hs.zca, hr, hx, hs.nextPC_even hinv hr⟩ hinv
  · exact StepTrapC.agree ⟨hs.intr, hs.fetch, hs.zca, hr, hx⟩ hinv
  · exact StepIllegalC.agree ⟨hs.intr, hs.fetch, hs.zca, hr, hx⟩ hinv

/-- `RV32_Arch_Model`'s step on a compressed step of the class. -/
theorem arch_try_step_classC (hs : StepC a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepNext a) :=
  (hs.agree hinv).arch

/-- **The step lemma for a compressed instruction.** Under `Rel`, on a compressed step of the class,
Sail's `try_step` succeeds (not waiting), its state holds `RV32_Arch_Model`'s next machine (after a retiring
instruction with `nextPC` its next parcel or its target, a trap entered with the cause and value Sail's
`execute` gives, or an illegal instruction with the parcel in `mtval`), and the frame is kept. -/
theorem try_step_eq_classC (h : Rel a s) (hs : StepC a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepNext a) s' ∧ Frame s s' :=
  (hs.agree h.inv).sail s h n

end LIFTRV32Sail.Sail_Bridge
