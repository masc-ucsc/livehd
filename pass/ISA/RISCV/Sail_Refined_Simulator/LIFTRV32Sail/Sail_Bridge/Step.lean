/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the step lemma

`StepI a` is a ClassI step of `RV32_Arch_Model`: no pending interrupt, a 32-bit instruction fetched from RAM
outside the devices (`FetchOK`), a ClassI instruction (`classI`), its load or store in RAM
outside the devices (`MemSide`), and no trap (it retires).

`try_step_eq`: under `Rel` and `StepI a`, Sail's `try_step` succeeds without waiting, and its
state holds `stepResult a`, which is `RV32_Arch_Model.try_step`'s next machine (`arch_try_step`). That
covers `minstret_increment`, the interrupt check, the fetch, the decoder (`ext_decode_eq`), the
execute lemma (`exec_classI`), `tick_pc` and the `minstret` update.

The jump offsets of JAL and the branches need no hypothesis: every decoded offset is even
(`decode_offsetEven`), and the pc is even (`Inv.pc0`), so Sail's `jump_to` assertion holds.

The class enters the proof only through the execute lemma and the even `nextPC`. So the step lemma
is proved once for any step with those facts (`StepOK`: `try_step_of`, `arch_try_step_of`), and
`try_step_eq` and `arch_try_step` are its instances for ClassI (`StepI.toStepOK`); the widened class
with M (`ClassIM.lean`) is another.

A step whose instruction traps (milestone M4: traps) does not retire. What the run theorems use of
any step is that `RV32_Arch_Model` and Sail agree on it (`StepAgree`), with the machine after the step
`RV32_Arch_Model.try_step`'s (`stepNext`); a `StepOK` step is one (`StepOK.agree`, `stepNext_of`), a trapping step
another (`StepTrap.agree`, `Trap.lean`).
-/
import LIFTRV32Sail.Sail_Bridge.StepBase
import LIFTRV32Sail.Sail_Bridge.Decode

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

set_option maxHeartbeats 4000000

/-- What `ExecSide` asks of a jump or branch offset holds for every decoded one: it is even. -/
def offsetEven : RV32_Arch_Model.Instr → Prop
  | .JAL imm _ => imm[0] = false
  | .BTYPE imm _ _ _ => imm[0] = false
  | _ => True

theorem append_zero_bit0 {n : Nat} (x : BitVec n) : (x ++ 0#1)[0] = false := by
  simp [BitVec.getElem_append]

theorem decode_offsetEven (a : RV32_Arch_Model.Machine) (w : BitVec 32) : offsetEven (RV32_Arch_Model.ext_decode a w) := by
  unfold RV32_Arch_Model.ext_decode
  simp only []
  repeat' split
  all_goals simp only [offsetEven]
  all_goals first | trivial | exact append_zero_bit0 _

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- The machine `RV32_Arch_Model.try_step` executes on: `minstret_increment` set from the counters' inhibit
bit, `nextPC` the word after the pc. -/
abbrev preExec (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  RV32_Arch_Model.set_next_pc { a with minstret_increment := RV32_Arch_Model.should_inc_minstret a a.priv } (a.pc + 4#32)

/-- The instruction at the pc. -/
abbrev instrAt (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Instr := RV32_Arch_Model.ext_decode a (fetchWord a)

/-- The side condition of a ClassI instruction, without the jump offsets (always even when decoded,
`decode_offsetEven`): the memory access of a load or store is `MemOK`. -/
def MemSide (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Instr → Prop
  | .LOAD imm rs1 _ _ w => MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | .STORE imm _ rs1 w => MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | _ => True

/-- **A ClassI step of `RV32_Arch_Model`**: no pending interrupt, a 32-bit instruction fetched from RAM
(`FetchOK`), a ClassI instruction, its memory access in RAM outside the devices (`MemSide`), and
no trap (the instruction retires). -/
structure StepI (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  classI : classI (instrAt a) = true
  mem : MemSide a (instrAt a)
  retire : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Retire_Success

/-- The machine after a ClassI step: the execute result, the pc moved to `nextPC`, and `minstret`
counted unless the instruction wrote it or the counter is inhibited. -/
def stepResult (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  let m := RV32_Arch_Model.tick_pc (RV32_Arch_Model.execute (preExec a) (instrAt a)).2
  if m.minstret_increment then m.setCsr { m.csr with minstret := m.csr.minstret + 1#64 } else m

theorem MemOK.congr {a a' : RV32_Arch_Model.Machine} {v : BitVec 32} {w : Nat} (h : MemOK a v w) (hh : a'.htif = a.htif)
    (hp : a'.plat = a.plat := by rfl) : MemOK a' v w where
  width := h.width
  aligned := h.aligned
  ram := hp ▸ h.ram
  mmio_r := by have := h.mmio_r; unfold RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable at this ⊢; rw [hh, hp]; exact this
  mmio_w := by have := h.mmio_w; unfold RV32_Arch_Model.within_mmio_writable RV32_Arch_Model.within_htif_writable at this ⊢; rw [hh, hp]; exact this

theorem rX_preExec (r : BitVec 5) : RV32_Arch_Model.rX_bits (preExec a) r = RV32_Arch_Model.rX_bits a r := rfl
theorem pc_preExec : (preExec a).pc = a.pc := rfl

/-- The side condition of the instruction at the pc, on the machine it executes on, from its memory
access alone (`MemSide`): a decoded jump or branch offset is even, and so is the pc. -/
theorem side_of_mem (hm : MemSide a (instrAt a)) (hinv : Inv a) : ExecSide (preExec a) (instrAt a) := by
  have he := decode_offsetEven a (fetchWord a)
  unfold instrAt at hm ⊢
  cases hi : RV32_Arch_Model.ext_decode a (fetchWord a) <;> rw [hi] at he hm <;> simp only [ExecSide, MemSide, offsetEven] at he hm ⊢
  all_goals try simp only [rX_preExec, pc_preExec]
  all_goals first
    | trivial
    | exact hm.congr rfl
    | (apply add_bit0 _ _ (by simpa using hinv.pc0); simp [BitVec.getElem_signExtend, he])

theorem StepI.side (hs : StepI a) (hinv : Inv a) : ExecSide (preExec a) (instrAt a) := side_of_mem hs.mem hinv

/-- `try_step` sets `minstret_increment` first; the machine it then works on. -/
abbrev withInc (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine := { a with minstret_increment := RV32_Arch_Model.should_inc_minstret a a.priv }

theorem FetchOK.congr {a a' : RV32_Arch_Model.Machine} (h : FetchOK a) (hpc : a'.pc = a.pc) (hm : a'.mem = a.mem)
    (hh : a'.htif = a.htif) (hmisa : a'.csr.misa = a.csr.misa) (hp : a'.plat = a.plat := by rfl) : FetchOK a' where
  align := by
    have := h.align
    simp only [RV32_Arch_Model.currentlyEnabled, hpc, hmisa] at this ⊢; exact this
  ram := by rw [hpc, hp]; exact h.ram
  mmio_lo := by
    have := h.mmio_lo
    unfold RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable at this ⊢
    rw [hpc, hh, hp]; exact this
  mmio_hi := by
    have := h.mmio_hi
    unfold RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable at this ⊢
    rw [hpc, hh, hp]; exact this
  word := by rw [hpc, hm]; exact h.word

theorem fetchWord_congr {a a' : RV32_Arch_Model.Machine} (hpc : a'.pc = a.pc) (hm : a'.mem = a.mem) :
    fetchWord a' = fetchWord a := by
  simp [fetchWord, hpc, hm]

/-- The low two bits of the fetched word are 0b11 (it is a 32-bit instruction). -/
theorem FetchOK.low (hf : FetchOK a) : (fetchWord a).extractLsb 1 0 = 0b11#2 := by
  have hw := hf.word
  simp only [RV32_Arch_Model.isRVC, Bool.not_eq_false', beq_iff_eq] at hw
  unfold fetchWord
  simp only [BitVec.toNat_eq, BitVec.extractLsb_toNat, toNat_append', Nat.shiftRight_eq_div_pow] at hw ⊢
  omega

theorem preExec_eq : preExec a = RV32_Arch_Model.set_next_pc (withInc a) (a.pc + 4#32) := rfl

theorem instrAt_withInc : RV32_Arch_Model.ext_decode (withInc a) (fetchWord (withInc a)) = instrAt a := rfl

/-- `nextPC` is even when the ClassI instruction retires. -/
theorem StepI.nextPC_even (hs : StepI a) (hinv : Inv a) :
    (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC[0] = false := by
  apply exec_nextPC_even _ hs.classI (hs.side hinv)
  show (a.pc + 4#32)[0] = false
  exact add_bit0 _ _ (by simpa using hinv.pc0) (by decide)

/-- **What the step lemma uses of a step**, whatever its instruction's class: no pending interrupt,
a 32-bit instruction fetched from RAM (`FetchOK`), no trap (it retires), Sail's `execute` on the
instruction is `RV32_Arch_Model`'s from every related state (`ExecRel`, the execute lemma), and `nextPC` stays
even. A ClassI step has it (`StepI.toStepOK`). -/
structure StepOK (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  retire : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Retire_Success
  exec : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a)
  nextPC : (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC[0] = false

/-- A ClassI step is `StepOK`: its execute lemma is `exec_classI`. -/
theorem StepI.toStepOK (hs : StepI a) (hinv : Inv a) : StepOK a where
  intr := hs.intr
  fetch := hs.fetch
  retire := hs.retire
  exec := fun _ h => exec_classI h (instrAt a) hs.classI (hs.side hinv)
  nextPC := hs.nextPC_even hinv

/-- Sail's `run_hart_active` on a `StepOK` step, after `minstret_increment` is set. -/
theorem run_hart_active_of (h : Rel (withInc a) s) (hs : StepOK a) (n : Nat) :
    ∃ s', run_hart_active n s =
        EStateM.Result.ok (Step.Step_Execute (ExecutionResult.Retire_Success (), zero_extend (fetchWord a))) s' ∧
      Rel (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 s' ∧ Frame s s' := by
  have hf : FetchOK (withInc a) := hs.fetch.congr rfl rfl rfl rfl
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hdec := ext_decode_eq h (fetchWord a) hs.fetch.low
  have h2 : Rel (preExec a) (s.setReg .nextPC (a.pc + 4#32)) := h.setNextPC _
  obtain ⟨s2, hx, hr, hfr⟩ := hs.exec _ h2
  have hfw : fetchWord (withInc a) = fetchWord a := rfl
  have hdi : RV32_Arch_Model.ext_decode (withInc a) (fetchWord a) = instrAt a := rfl
  have hpc : (withInc a).pc = a.pc := rfl
  have hret := hs.retire
  rw [hret] at hx
  refine ⟨s2, ?_, hr, (Frame.setModeled s .nextPC _ (Or.inl rfl)).trans hfr⟩
  have hd := h.dispatchInterrupt
  rw [hint] at hd
  sail_simp [run_hart_active, h.readReg .cur_privilege _ rfl, hd, h.fetch hf, ext_fetch_hook, sail_instr_announce,
    hdec, get_config_print_instr, is_landing_pad_expected, h.readReg .elp _ rfl, landing_pad_bits_backwards,
    h.readReg .PC _ rfl, Sail.BitVec.addInt, instrAt_withInc, hx, resToSail, hfw, hdi, hpc]

/-- Sail's `run_hart_active` on a ClassI step, after `minstret_increment` is set. -/
theorem run_hart_active_eq (h : Rel (withInc a) s) (hs : StepI a) (n : Nat) :
    ∃ s', run_hart_active n s =
        EStateM.Result.ok (Step.Step_Execute (ExecutionResult.Retire_Success (), zero_extend (fetchWord a))) s' ∧
      Rel (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 s' ∧ Frame s s' :=
  run_hart_active_of h (hs.toStepOK (h.inv.congr rfl rfl rfl h.inv.pc0)) n

/-- `RV32_Arch_Model`'s step on a `StepOK` step. -/
theorem arch_try_step_of (hs : StepOK a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepResult a) := by
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf : RV32_Arch_Model.fetch (withInc a) = .F_Base (fetchWord a) :=
    arch_fetch (hs.fetch.congr rfl rfl rfl rfl) (by show a.pc[0] = false; simpa using hinv.pc0)
  have hret := hs.retire
  rcases hX : RV32_Arch_Model.execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active stepResult
  simp only [withInc] at hint hf
  simp only [hint, hf]
  erw [hX]
  rfl

/-- `RV32_Arch_Model`'s step on a ClassI step. -/
theorem arch_try_step (hs : StepI a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepResult a) :=
  arch_try_step_of (hs.toStepOK hinv) hinv

/-- **The step lemma, for any `StepOK` step.** Under `Rel`, Sail's `try_step` succeeds (not
waiting), its state holds `RV32_Arch_Model`'s next machine, and the frame is kept. -/
theorem try_step_of (h : Rel a s) (hs : StepOK a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepResult a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_of h1 hs n
  have hn := hs.nextPC
  have h3 := h2.tickPC hn
  -- the machine after tick_pc and its minstret_increment
  have hmi : (RV32_Arch_Model.tick_pc (RV32_Arch_Model.execute (preExec a) (instrAt a)).2).minstret_increment =
      (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.minstret_increment := rfl
  cases hinc : (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.minstret_increment
  · refine ⟨St.setReg s2 .PC (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC, ?_, ?_, ?_⟩
    · sail_simp [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl,
        h.should_inc_minstret, h1.readReg .hart_state _ rfl, hrun, h2.readReg .hart_state _ rfl, hart_is_active,
        tick_pc, h2.readReg .nextPC _ rfl, h3.readReg .PC _ rfl, pc_write_callback,
        h3.readReg .minstret_increment _ rfl, hmi, hinc, get_config_rvfi, ext_post_step_hook]
    · simp only [stepResult, hmi, hinc]; exact h3
    · exact ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
        (Frame.setModeled _ .PC _ (by simp))
  · have h4 := h3.setMinstret ((RV32_Arch_Model.execute (preExec a) (instrAt a)).2.csr.minstret + 1#64)
    refine ⟨(St.setReg s2 .PC (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC).setReg .minstret
      ((RV32_Arch_Model.execute (preExec a) (instrAt a)).2.csr.minstret + 1#64), ?_, ?_, ?_⟩
    · sail_simp [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl,
        h.should_inc_minstret, h1.readReg .hart_state _ rfl, hrun, h2.readReg .hart_state _ rfl, hart_is_active,
        tick_pc, h2.readReg .nextPC _ rfl, h3.readReg .PC _ rfl, pc_write_callback,
        h3.readReg .minstret_increment _ rfl, hmi, hinc,
        h3.readReg .minstret (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.csr.minstret rfl, Sail.BitVec.addInt,
        get_config_rvfi, ext_post_step_hook]
    · simp only [stepResult, hmi, hinc, ite_true]; exact h4
    · exact (((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
        (Frame.setModeled _ .PC _ (by simp))).trans (Frame.setModeled _ .minstret _ (by simp))

/-- **The step lemma.** Under `Rel`, on a ClassI step, Sail's `try_step` succeeds (not waiting),
its state holds `RV32_Arch_Model`'s next machine, and the frame is kept. -/
theorem try_step_eq (h : Rel a s) (hs : StepI a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepResult a) s' ∧ Frame s s' :=
  try_step_of h (hs.toStepOK h.inv) n

/-! ## The step's result, retire or trap (milestone M4: traps)

A step that traps does not retire, so `stepResult` (the retire case) is not its result. The machine
after any step is `RV32_Arch_Model.try_step`'s own (`stepNext`); a step is one the run theorems can take when
`RV32_Arch_Model.try_step` and Sail's `try_step` agree on it (`StepAgree`). A `StepOK` step (it retires) is one
(`StepOK.agree`, with `stepNext_of`); a step whose instruction traps is another (`Trap.lean`). -/

/-- **The machine after a step**: `RV32_Arch_Model.try_step`'s (the machine itself when `try_step` stops on an
instruction `RV32_Arch_Model` does not model). -/
def stepNext (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  match RV32_Arch_Model.try_step a with
  | .stepped _ m => m
  | .unsupported _ => a

/-- **What the run theorems use of one step, whatever its result** (retire or trap): `RV32_Arch_Model.try_step`
steps, not waiting, to `stepNext a`; and from every related Sail state, Sail's `try_step` succeeds, not
waiting, in a state related to `stepNext a`, frame kept. -/
structure StepAgree (a : RV32_Arch_Model.Machine) : Prop where
  arch : RV32_Arch_Model.try_step a = .stepped false (stepNext a)
  sail : ∀ (s : St), Rel a s → ∀ n : Nat,
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepNext a) s' ∧ Frame s s'

/-- On a step that retires (`StepOK`), the machine after the step is `stepResult`. -/
theorem stepNext_of (hs : StepOK a) (hinv : Inv a) : stepNext a = stepResult a := by
  simp only [stepNext, arch_try_step_of hs hinv]

/-- A step that retires (`StepOK`) is one the run theorems can take. -/
theorem StepOK.agree (hs : StepOK a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_of hs hinv]; exact arch_try_step_of hs hinv
  sail := fun _ h n => by rw [stepNext_of hs hinv]; exact try_step_of h hs n

end LIFTRV32Sail.Sail_Bridge
