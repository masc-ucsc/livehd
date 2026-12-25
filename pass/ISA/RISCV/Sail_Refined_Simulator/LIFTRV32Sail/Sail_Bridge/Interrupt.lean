/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: a step that takes a pending interrupt (milestone M4: interrupts and fetch faults)

Every step the proofs took so far had no pending interrupt (`dispatchInterrupt a a.priv = none`). This
module proves the other case: a step on which an interrupt is pending and enabled.

**The dispatch** (`RV32_Arch_Model/Trap.lean`: `getPendingSet`, `findPendingInterrupt`, `dispatchInterrupt`; Sail's
`SysControl.lean`). Sail's `dispatchInterrupt` is `RV32_Arch_Model`'s under `Rel` for every result: that is
`Rel.dispatchInterrupt` (`StepBase.lean`, M2.4), which reads `mip`, `mie`, `mideleg` (0), `mstatus.MIE`
and the privilege; the steps so far used only its `none` case. `mideleg` is 0, so the pending set of
Supervisor is empty and an interrupt is always taken to Machine (`dispatchInterrupt_machine`); Sail then
returns `some (i, Machine)` (`Rel.dispatchInterrupt_some`).

**The trap** (`handle_interrupt`): `trap_handler` to Machine with the interrupt bit set, the interrupt's
cause, the pc as `mepc` and no value (`mtval` := 0), then `set_next_pc` of the trap vector (direct, or
vectored: the base plus 4 times the cause). Slice 2's `Rel.trap_handler` covers `intr = true`, so
`Rel.handle_interrupt` is that and `set_next_pc`, as `Rel.handle_exception` is for an exception.

**The step** (`StepIntr`: an interrupt is pending): both `run_hart_active`s return
`Step_Pending_Interrupt`, without fetching; both `try_step`s run `handle_interrupt`, then `tick_pc`, and do
not count `minstret` (`arch_try_step_intr`, `try_step_intr`); the machine after the step is
`intrResult a`. It is a step `RV32_Arch_Model` and Sail agree on (`StepIntr.agree`, `StepAgree`), so the run
theorems take it. An interrupt becomes pending through the CLINT: a store to `msip` or `mtimecmp`
(`clint_dispatch`, `Device.lean`) or the driver's `tick_clock` (`Rel.tick_clock`), all already proved.

Sail's monad is stepped by rewriting (`sail_rw`, `Device.lean`); no proof here unfolds `bind`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.Trap

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## The dispatch -/

/-- `mideleg` is 0, so `RV32_Arch_Model`'s pending set of Supervisor is empty: a pending set is Machine's. -/
theorem getPendingSet_machine {p : LIFTRV.Priv} {ip : BitVec 32} {q : LIFTRV.Priv}
    (hg : RV32_Arch_Model.getPendingSet a p = some (ip, q)) : q = .machine := by
  unfold RV32_Arch_Model.getPendingSet at hg
  have hz : (a.csr.mip &&& (a.csr.mie &&& (0#32 : BitVec 32)) != 0#32) = false := by simp
  simp only [hz, Bool.and_false, Bool.false_eq_true, ite_false] at hg
  split at hg
  · simp only [Option.some.injEq, Prod.mk.injEq] at hg
    exact hg.2.symm
  · simp at hg

/-- A dispatched interrupt goes to Machine. -/
theorem dispatchInterrupt_machine {p : LIFTRV.Priv} {i : RV32_Arch_Model.InterruptType} {q : LIFTRV.Priv}
    (hd : RV32_Arch_Model.dispatchInterrupt a p = some (i, q)) : q = .machine := by
  unfold RV32_Arch_Model.dispatchInterrupt at hd
  rcases hgp : RV32_Arch_Model.getPendingSet a p with _ | ⟨ip, q'⟩
  · rw [hgp] at hd; simp at hd
  · rw [hgp] at hd
    simp only at hd
    rcases hf : RV32_Arch_Model.findPendingInterrupt ip with _ | j
    · rw [hf] at hd; simp at hd
    · rw [hf] at hd
      simp only [Option.some.injEq, Prod.mk.injEq] at hd
      rw [← hd.2]
      exact getPendingSet_machine hgp

/-- Sail's cause code of an interrupt is `RV32_Arch_Model`'s. -/
theorem interruptType_bits_eq (i : RV32_Arch_Model.InterruptType) :
    LeanRV32IMC.Functions.interruptType_bits_forwards (intrToSail i) = RV32_Arch_Model.interruptType_bits_forwards i := by
  cases i <;> rfl

/-- **Sail's `dispatchInterrupt` on a pending interrupt**, under `Rel`: `RV32_Arch_Model`'s interrupt, to Machine,
state unchanged (`Rel.dispatchInterrupt`'s `some` case). -/
theorem Rel.dispatchInterrupt_some (h : Rel a s) {i : RV32_Arch_Model.InterruptType} {q : LIFTRV.Priv}
    (hd : RV32_Arch_Model.dispatchInterrupt a a.priv = some (i, q)) :
    LeanRV32IMC.Functions.dispatchInterrupt (privToSail a.priv) s =
      EStateM.Result.ok (some (intrToSail i, Privilege.Machine)) s := by
  have hq := dispatchInterrupt_machine hd
  subst hq
  rw [h.dispatchInterrupt, hd]
  rfl

/-! ## The trap: `handle_interrupt` -/

/-- **Sail's `handle_interrupt` is `RV32_Arch_Model`'s, under `Rel`**: the trap of interrupt `i` to Machine (`mcause`
with the interrupt bit and the cause, `mepc` the pc, `mtval` 0, `mstatus`, Machine mode) by slice 2's
`Rel.trap_handler` with `intr = true`, then `nextPC` the trap vector. Sail's state is related to `RV32_Arch_Model`'s
machine after it, frame kept. -/
theorem Rel.handle_interrupt (h : Rel a s) (i : RV32_Arch_Model.InterruptType) :
    ∃ s', LeanRV32IMC.Functions.handle_interrupt (intrToSail i) Privilege.Machine s = .ok () s' ∧
      Rel (RV32_Arch_Model.handle_interrupt a i .machine) s' ∧ Frame s s' := by
  obtain ⟨s1, e1, h1, hf1⟩ := h.trap_handler true (RV32_Arch_Model.interruptType_bits_forwards i) a.pc none
  refine ⟨_, ?_, h1.setNextPC _, hf1.trans (Frame.setModeled _ .nextPC _ (Or.inl rfl))⟩
  sail_rw [LeanRV32IMC.Functions.handle_interrupt, h.readReg .PC _ rfl, interruptType_bits_eq, e1,
    set_next_pc, sail_branch_announce]
  rfl

/-- The trap vector `handle_interrupt` jumps to (Machine) is even. -/
theorem handle_interrupt_nextPC_even (m : RV32_Arch_Model.Machine) (i : RV32_Arch_Model.InterruptType) :
    (RV32_Arch_Model.handle_interrupt m i .machine).nextPC[0] = false := by
  simp only [RV32_Arch_Model.handle_interrupt, RV32_Arch_Model.trap_handler, RV32_Arch_Model.set_next_pc]
  exact prepare_trap_vector_even _ _ _

/-! ## A step that takes a pending interrupt -/

/-- **A step on which an interrupt is pending and enabled**: `RV32_Arch_Model`'s `dispatchInterrupt` returns one.
Nothing else is asked: the step does not fetch. -/
structure StepIntr (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv ≠ none

/-- **The machine after a step that takes an interrupt**: the trap entered from the machine with
`minstret_increment` set (`handle_interrupt`: `mcause`, `mepc`, `mtval`, `mstatus`, Machine mode,
`nextPC` the trap vector), then `tick_pc`; `minstret` is not counted. -/
def intrResult (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  match RV32_Arch_Model.dispatchInterrupt a a.priv with
  | some (i, p) => RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_interrupt (withInc a) i p)
  | none => a

theorem StepIntr.some (hs : StepIntr a) : ∃ i, RV32_Arch_Model.dispatchInterrupt a a.priv = some (i, .machine) := by
  rcases hd : RV32_Arch_Model.dispatchInterrupt a a.priv with _ | ⟨i, q⟩
  · exact absurd hd hs.intr
  · exact ⟨i, by rw [dispatchInterrupt_machine hd]⟩

theorem intrResult_eq {i : RV32_Arch_Model.InterruptType} (hd : RV32_Arch_Model.dispatchInterrupt a a.priv = some (i, .machine)) :
    intrResult a = RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_interrupt (withInc a) i .machine) := by
  simp only [intrResult, hd]

/-- `RV32_Arch_Model`'s step on a step that takes an interrupt: `handle_interrupt`, then `tick_pc`; no `minstret`. -/
theorem arch_try_step_intr (hs : StepIntr a) : RV32_Arch_Model.try_step a = .stepped false (intrResult a) := by
  obtain ⟨i, hd⟩ := hs.some
  have hd' : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = some (i, .machine) := hd
  rw [intrResult_eq hd]
  unfold RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active
  simp only [withInc] at hd'
  simp only [hd']
  rfl

/-- **The step lemma for a step that takes an interrupt.** Under `Rel`, Sail's `try_step` succeeds (not
waiting): its `dispatchInterrupt` returns `RV32_Arch_Model`'s interrupt, its `handle_interrupt` enters the trap as
`RV32_Arch_Model`'s does (`Rel.handle_interrupt`), `tick_pc` moves the pc to the trap vector, and `minstret` is not
counted. Its state holds `intrResult a`, the frame kept. -/
theorem try_step_intr (h : Rel a s) (hs : StepIntr a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (intrResult a) s' ∧ Frame s s' := by
  obtain ⟨i, hd⟩ := hs.some
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  have hd' : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = some (i, .machine) := hd
  have hds := h1.dispatchInterrupt_some hd'
  obtain ⟨s3, hexc, h3, hf3⟩ := h1.handle_interrupt i
  have h4 := h3.tickPC (handle_interrupt_nextPC_even _ i)
  rw [intrResult_eq hd]
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf3).trans
    (Frame.setModeled _ .PC _ (by simp))⟩
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, run_hart_active, h1.readReg .cur_privilege _ rfl, hds, get_config_print_instr,
    hexc, h3.readReg .hart_state _ rfl, LeanRV32IMC.Functions.tick_pc, h3.readReg .nextPC _ rfl,
    h4.readReg .PC _ rfl, pc_write_callback, h4.readReg .minstret_increment _ rfl, Bool.false_and,
    ext_post_step_hook]

/-- On a step that takes an interrupt, the machine after the step is `intrResult`. -/
theorem stepNext_intr (hs : StepIntr a) : stepNext a = intrResult a := by
  simp only [stepNext, arch_try_step_intr hs]

/-- **A step that takes an interrupt is one the run theorems can take** (`StepAgree`). -/
theorem StepIntr.agree (hs : StepIntr a) : StepAgree a where
  arch := by rw [stepNext_intr hs]; exact arch_try_step_intr hs
  sail := fun _ h n => by rw [stepNext_intr hs]; exact try_step_intr h hs n

/-- An interrupt leaves HTIF alone. -/
theorem intrResult_htif (hs : StepIntr a) : (intrResult a).htif = a.htif := by
  obtain ⟨i, hd⟩ := hs.some
  rw [intrResult_eq hd]
  simp only [RV32_Arch_Model.tick_pc, RV32_Arch_Model.handle_interrupt, RV32_Arch_Model.trap_handler, RV32_Arch_Model.set_next_pc]

end LIFTRV32Sail.Sail_Bridge
