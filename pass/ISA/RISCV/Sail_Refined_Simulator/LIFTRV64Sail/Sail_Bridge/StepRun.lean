/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the step theorem

`Rel.run_hart_active64`: under `Rel` and the class `StepOK64` (`Step.lean`), Sail's `run_hart_active` returns
`Arch_Model.run_hart_active`'s step result (as Sail's) in a related state, with the facts the rest of the step needs
(`StepFacts`). `Rel.try_step64`: then Sail's `try_step n true` succeeds, not waiting, in a state related to
`Arch_Model.try_step`'s machine. `StepAgree64` packs it for the run (`Run.lean`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Step

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : Arch_Model.Machine} {s : St}

/-- `Arch_Model`'s step result as Sail's. -/
def stepToSail : Arch_Model.Step → Step
  | .Step_Pending_Interrupt i p => .Step_Pending_Interrupt (intrToSail i, privToSail p)
  | .Step_Fetch_Failure v e => .Step_Fetch_Failure (.Virtaddr v, excToSail e)
  | .Step_Execute r w => .Step_Execute (resToSail r, w)

/-- What the rest of the step needs of `run_hart_active`'s result and machine: an interrupt is taken to Machine, or to
Supervisor from User or Supervisor mode with S enabled; an executed instruction that retires (or waits) leaves
`nextPC` even, and a trap result traps with `CTL_TRAP` from the machine's privilege. -/
def StepFacts : Arch_Model.Step → Arch_Model.Machine → Prop
  | .Step_Pending_Interrupt _ p, m =>
    p = .machine ∨ (p = .supervisor ∧ m.priv ≠ .machine ∧ Arch_Model.currentlyEnabled m .Ext_S = true)
  | .Step_Fetch_Failure _ _, _ => True
  | .Step_Execute r _, m => (r = .Retire_Success ∨ r = .Enter_Wait .WAIT_WFI → m.nextPC.getLsbD 0 = false) ∧
      (∀ p ctl pc, r = .Trap p ctl pc → p = m.priv ∧ ∃ ex, ctl = .CTL_TRAP ex)

/-- `getPendingSet` takes an interrupt to Machine or to Supervisor. -/
theorem getPendingSet_priv {p : LIFTRV.Priv} {ip : BitVec 64} {q : LIFTRV.Priv}
    (hg : Arch_Model.getPendingSet a p = some (ip, q)) : q = .machine ∨ q = .supervisor := by
  unfold Arch_Model.getPendingSet at hg
  dsimp only at hg
  split at hg
  · simp only [Option.some.injEq, Prod.mk.injEq] at hg; exact Or.inl hg.2.symm
  · split at hg
    · simp only [Option.some.injEq, Prod.mk.injEq] at hg; exact Or.inr hg.2.symm
    · simp at hg

theorem arch_dispatch_priv {p : LIFTRV.Priv} {i : Arch_Model.InterruptType} {q : LIFTRV.Priv}
    (hd : Arch_Model.dispatchInterrupt a p = some (i, q)) : q = .machine ∨ q = .supervisor := by
  unfold Arch_Model.dispatchInterrupt at hd
  rcases hg : Arch_Model.getPendingSet a p with _ | ⟨ip, q'⟩
  · rw [hg] at hd; simp at hd
  · rw [hg] at hd
    simp only at hd
    cases hf : Arch_Model.findPendingInterrupt ip with
    | none => rw [hf] at hd; simp at hd
    | some j =>
      rw [hf] at hd
      simp only [Option.some.injEq, Prod.mk.injEq] at hd
      obtain ⟨-, rfl⟩ := hd
      exact getPendingSet_priv hg

/-- The facts of a pending interrupt (`StepFacts`), from the class's `IntrOK`. -/
theorem intr_facts (hi : IntrOK a) {i : Arch_Model.InterruptType} {q : LIFTRV.Priv}
    (hd : Arch_Model.dispatchInterrupt a a.priv = some (i, q)) : StepFacts (.Step_Pending_Interrupt i q) a := by
  rcases arch_dispatch_priv hd with rfl | rfl
  · exact Or.inl rfl
  · exact Or.inr ⟨rfl, arch_dispatch_super hi hd⟩

theorem Rel.decRegs (h : Rel a s) : DecRegs a s :=
  DecRegs.of_regs (h.readReg .misa _ rfl) (h.readReg .cur_privilege _ rfl) ⟨_, h.readReg .mseccfg _ rfl⟩
    ⟨_, h.readReg .menvcfg _ rfl⟩ ⟨_, h.readReg .senvcfg _ rfl⟩

theorem MemOK.congr {m m' : Arch_Model.Machine} {x : BitVec 64} {w : Nat} (hm : MemOK m x w) (hh : m'.htif = m.htif) :
    MemOK m' x w := by
  refine ⟨hm.pos, hm.ram, ?_, ?_⟩
  · have := hm.mmio_r
    unfold Arch_Model.within_mmio_readable Arch_Model.within_htif_readable Arch_Model.within_htif_writable at this ⊢
    rw [hh]; exact this
  · have := hm.mmio_w
    unfold Arch_Model.within_mmio_writable Arch_Model.within_htif_writable at this ⊢
    rw [hh]; exact this

theorem memOK64.congr {m m' : Arch_Model.Machine} {n : Nat} {x : BitVec 64} (hm : memOK64 m n x)
    (hh : m'.htif = m.htif) : memOK64 m' n x := by
  rcases hm with hm | hm
  · exact Or.inl (hm.congr hh)
  · exact Or.inr (hm.congr hh)

theorem MemSide.inc {i : Arch_Model.Instr} (hm : MemSide a i) (b : Bool) :
    MemSide { a with minstret_increment := b } i := by
  cases i
  all_goals (try (exact True.intro))
  all_goals first
    | exact LoadOK.congrX (m := a) (m' := { a with minstret_increment := b }) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩ hm
    | exact StoreOK.congrX (m := a) (m' := { a with minstret_increment := b }) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩ hm
    | exact ⟨hm.1.congr rfl, hm.2⟩
    | exact ⟨⟨MemOK.congr hm.1.mem rfl, hm.1.lo, hm.1.hi, hm.1.al⟩, hm.2⟩

/-- On a fetch the bridge covers, the fetch's result does not look at `minstret_increment`. -/
theorem fetch1_inc (hf : FetchOK a) (b : Bool) :
    (Arch_Model.fetch { a with minstret_increment := b }).1 = (Arch_Model.fetch a).1 := by
  have e1 : Arch_Model.currentlyEnabled { a with minstret_increment := b } .Ext_Zca =
      Arch_Model.currentlyEnabled a .Ext_Zca := rfl
  have e2 : ∀ p n, Arch_Model.mem_read { a with minstret_increment := b } .InstructionFetch p n =
      Arch_Model.mem_read a .InstructionFetch p n := fun _ _ => rfl
  unfold Arch_Model.fetch
  simp only [e1]
  split
  · rfl
  · rcases hf with hf | ⟨hfb, -, -⟩
    · exfalso
      rename_i hc
      simp only [Misaligned] at hf
      simp [hf] at hc
    · have hfb' : FetchBare { a with minstret_increment := b } := hfb
      simp only [arch_xlat_fetch hfb, arch_xlat_fetch hfb', e2]
      cases Arch_Model.mem_read a .InstructionFetch a.pc 2 with
      | Err e => rfl
      | Ok ilo =>
        by_cases hr : Arch_Model.isRVC ilo = true
        · simp only [hr, ↓reduceIte]
        · simp only [hr, Bool.false_eq_true, ↓reduceIte, arch_xlat_fetch hfb, arch_xlat_fetch hfb', e2]
          cases Arch_Model.mem_read a .InstructionFetch (a.pc + 2#64) 2 <;> rfl

/-- The class does not look at `minstret_increment`. -/
theorem StepOK64.inc (hc : StepOK64 a) (b : Bool) : StepOK64 { a with minstret_increment := b } := by
  have e1 : Arch_Model.dispatchInterrupt { a with minstret_increment := b } a.priv =
      Arch_Model.dispatchInterrupt a a.priv := rfl
  refine ⟨hc.intr, fun hd => ?_, fun i hi => ?_⟩
  · rcases hc.fetch (e1 ▸ hd) with hm | ⟨hfb, hm, hm2⟩
    · exact Or.inl hm
    · exact Or.inr ⟨hfb, hm.congr rfl, fun hr => (hm2 hr).congr rfl⟩
  · have e3 : instrOf { a with minstret_increment := b } = instrOf a := by
      unfold instrOf
      rw [e1]
      cases hd : Arch_Model.dispatchInterrupt a a.priv with
      | some q => rfl
      | none =>
        simp only
        rw [fetch1_inc (hc.fetch hd) b]
        rfl
    exact (hc.mem i (e3 ▸ hi)).inc b

/-- The facts of an executed instruction (`StepFacts`). -/
theorem exec_facts {m : Arch_Model.Machine} {i : Arch_Model.Instr} (hi : covered i) (hs : ExecSide m i)
    (hn : m.nextPC.getLsbD 0 = false) (w : BitVec 32) :
    StepFacts (.Step_Execute (Arch_Model.execute m i).1 w) (Arch_Model.execute m i).2 := by
  simp only [StepFacts]
  exact ⟨fun _ => execute_nextPC_even hi hs hn, fun _ _ _ ht => execute_trap hi hs ht⟩

theorem add2_even (x : BitVec 64) (hx : x.getLsbD 0 = false) : (x + 2#64).getLsbD 0 = false :=
  add_bit0_64 _ _ hx (by decide)

theorem add4_even (x : BitVec 64) (hx : x.getLsbD 0 = false) : (x + 4#64).getLsbD 0 = false :=
  add_bit0_64 _ _ hx (by decide)

/-- **Sail's `run_hart_active` is `Arch_Model`'s, under `Rel`, on a step of the class.** -/
theorem Rel.run_hart_active64 (h : Rel a s) (hc : StepOK64 a) (hdc : DecCov) (n : Nat) :
    ∃ s', LeanRV64IMAC.Functions.run_hart_active n s = .ok (stepToSail (Arch_Model.run_hart_active a).1) s' ∧
      Rel (Arch_Model.run_hart_active a).2 s' ∧
      StepFacts (Arch_Model.run_hart_active a).1 (Arch_Model.run_hart_active a).2 := by
  have hd := h.dispatchInterrupt hc.intr a.priv
  have hp := h.readReg .cur_privilege _ rfl
  cases hdi : Arch_Model.dispatchInterrupt a a.priv with
  | some q =>
    obtain ⟨i, p⟩ := q
    have ha : Arch_Model.run_hart_active a = (.Step_Pending_Interrupt i p, a) := by
      simp only [Arch_Model.run_hart_active, hdi]
    rw [ha]; rw [hdi] at hd
    refine ⟨s, ?_, h, intr_facts hc.intr hdi⟩
    sail_simp64 [LeanRV64IMAC.Functions.run_hart_active, hp, hd, stepToSail]
  | none =>
    rw [hdi] at hd
    have hf := h.fetch64 (hc.fetch hdi)
    have hfr := arch_fetch_frame (hc.fetch hdi)
    have hdec := h.decRegs
    have hlp := h.lpad
    have hz' := h.cE_Zca
    cases hfa : (Arch_Model.fetch a).1 with
    | F_Error e addr =>
      have hF : Arch_Model.fetch a = (.F_Error e addr, a) := Prod.ext hfa hfr
      have ha : Arch_Model.run_hart_active a = (.Step_Fetch_Failure addr e, a) := by
        simp only [Arch_Model.run_hart_active, hdi, hF]
      rw [ha]; rw [hfa] at hf
      refine ⟨s, ?_, h, trivial⟩
      sail_simp64 [LeanRV64IMAC.Functions.run_hart_active, hp, hd, hf, ext_fetch_hook, fetchToSail, stepToSail]
    | F_RVC h16 =>
      have hF : Arch_Model.fetch a = (.F_RVC h16, a) := Prod.ext hfa hfr
      rw [hfa] at hf
      cases hz : Arch_Model.currentlyEnabled a .Ext_Zca
      · -- C off: an illegal instruction, the machine unchanged
        have ha : Arch_Model.run_hart_active a = (.Step_Execute .Illegal_Instruction (h16.zeroExtend 32), a) := by
          simp only [Arch_Model.run_hart_active, hdi, hF, hz, Bool.false_eq_true, ite_false]
        rw [ha]
        have hdc' := ext_decode_compressed_eq_off hdec hz h16
        rw [hz] at hz'
        have hfacts : StepFacts (.Step_Execute .Illegal_Instruction (h16.zeroExtend 32)) a := by
          simp [StepFacts]
        refine ⟨s, ?_, h, hfacts⟩
        sail_simp64 [LeanRV64IMAC.Functions.run_hart_active, hp, hd, hf, ext_fetch_hook, fetchToSail, stepToSail,
          sail_instr_announce, hdc', get_config_print_instr, hlp, hz', resToSail, zero_extend, Sail.BitVec.zeroExtend]
      · -- C on: the parcel's instruction, `nextPC` the next parcel
        have hi : instrOf a = some (Arch_Model.ext_decode_compressed h16) := by
          simp only [instrOf, hdi, hfa, hz, ite_true]
        have hm := (hc.mem _ hi).npc (a.pc + 2#64)
        have hcov := hdc.cmp h16
        have h1 : Rel (Arch_Model.set_next_pc a (a.pc + 2#64)) (s.setReg .nextPC (a.pc + 2#64)) := h.setNextPC _
        have hside : ExecSide (Arch_Model.set_next_pc a (a.pc + 2#64)) (Arch_Model.ext_decode_compressed h16) :=
          side_of_mem hm h.inv.pc0 hcov.2
        obtain ⟨s2, hx, hr⟩ := exec_isem64 h1 hcov.1 hside
        have ha : Arch_Model.run_hart_active a =
            (.Step_Execute (Arch_Model.execute (Arch_Model.set_next_pc a (a.pc + 2#64))
              (Arch_Model.ext_decode_compressed h16)).1 (h16.zeroExtend 32),
             (Arch_Model.execute (Arch_Model.set_next_pc a (a.pc + 2#64)) (Arch_Model.ext_decode_compressed h16)).2) := by
          simp only [Arch_Model.run_hart_active, hdi, hF, hz, ite_true]
        rw [ha]
        have hdc' := ext_decode_compressed_eq_on hdec hz h16
        rw [hz] at hz'
        refine ⟨s2, ?_, hr, exec_facts hcov.1 hside (add2_even _ h.inv.pc0) _⟩
        sail_simp64 [LeanRV64IMAC.Functions.run_hart_active, hp, hd, hf, ext_fetch_hook, fetchToSail, stepToSail,
          sail_instr_announce, hdc', get_config_print_instr, hlp, hz', h.readReg .PC _ rfl, Sail.BitVec.addInt,
          BitVec.reduceOfInt, hx, zero_extend, Sail.BitVec.zeroExtend]
    | F_Base w =>
      have hF : Arch_Model.fetch a = (.F_Base w, a) := Prod.ext hfa hfr
      rw [hfa] at hf
      have hi : instrOf a = some (Arch_Model.ext_decode a w) := by
        simp only [instrOf, hdi, hfa]
      have hm := (hc.mem _ hi).npc (a.pc + 4#64)
      have hcov := hdc.base a w (fetch_base_low hfa)
      have h1 : Rel (Arch_Model.set_next_pc a (a.pc + 4#64)) (s.setReg .nextPC (a.pc + 4#64)) := h.setNextPC _
      have hside : ExecSide (Arch_Model.set_next_pc a (a.pc + 4#64)) (Arch_Model.ext_decode a w) :=
        side_of_mem hm h.inv.pc0 hcov.2
      obtain ⟨s2, hx, hr⟩ := exec_isem64 h1 hcov.1 hside
      have ha : Arch_Model.run_hart_active a =
          (.Step_Execute (Arch_Model.execute (Arch_Model.set_next_pc a (a.pc + 4#64)) (Arch_Model.ext_decode a w)).1 w,
           (Arch_Model.execute (Arch_Model.set_next_pc a (a.pc + 4#64)) (Arch_Model.ext_decode a w)).2) := by
        simp only [Arch_Model.run_hart_active, hdi, hF]
      rw [ha]
      have hdc' := ext_decode_eq hdec w (fetch_base_low hfa)
      refine ⟨s2, ?_, hr, exec_facts hcov.1 hside (add4_even _ h.inv.pc0) _⟩
      sail_simp64 [LeanRV64IMAC.Functions.run_hart_active, hp, hd, hf, ext_fetch_hook, fetchToSail, stepToSail,
        sail_instr_announce, hdc', get_config_print_instr, hlp, h.readReg .PC _ rfl, Sail.BitVec.addInt,
        BitVec.reduceOfInt, hx, zero_extend, Sail.BitVec.zeroExtend]

/-! ## The step -/

/-- **What the run uses of one step** (route 1's RV32 `StepAgree`): from every related Sail state, Sail's `try_step`
succeeds, not waiting, in a state related to `Arch_Model.try_step`'s machine. -/
def StepAgree64 (a : Arch_Model.Machine) : Prop :=
  ∀ (s : St), Rel a s → ∀ n : Nat,
    ∃ s', LeanRV64IMAC.Functions.try_step n true s = .ok false s' ∧ Rel (Arch_Model.try_step a).2 s'

/-- The rewriting of the end of Sail's `try_step` (after the handler): `tick_pc`, the `minstret` count, the hooks. -/
syntax "step_simp" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| step_simp [$args,*]) => `(tactic| sail_simp64 [LeanRV64IMAC.Functions.try_step, ext_pre_step_hook,
      LeanRV64IMAC.Functions.tick_pc, pc_write_callback, get_config_rvfi, ext_post_step_hook, hart_is_active,
      get_config_print_instr, stepToSail, resToSail, Sail.BitVec.addInt, BitVec.reduceOfInt, $args,*])

/-- **The step theorem**: on a step of the class (`StepOK64`), from every Sail state related to the machine, Sail's
`try_step n true` succeeds, not waiting, in a state related to `Arch_Model.try_step`'s machine. -/
theorem Rel.try_step64 (h : Rel a s) (hc : StepOK64 a) (hdc : DecCov) (n : Nat) :
    ∃ s', LeanRV64IMAC.Functions.try_step n true s = .ok false s' ∧ Rel (Arch_Model.try_step a).2 s' := by
  have hinc := h.should_inc_minstret a.priv
  have hp := h.readReg .cur_privilege _ rfl
  have h1 := h.setMinstretIncrement (Arch_Model.should_inc_minstret a a.priv)
  have hc1 := hc.inc (Arch_Model.should_inc_minstret a a.priv)
  obtain ⟨s2, hrun, h2, hfacts⟩ := h1.run_hart_active64 hc1 hdc n
  have hhs1 := h1.readReg .hart_state _ rfl
  dsimp only [Arch_Model.try_step]
  generalize Arch_Model.run_hart_active { a with minstret_increment := Arch_Model.should_inc_minstret a a.priv } = r
    at hrun h2 hfacts ⊢
  obtain ⟨st, m2⟩ := r
  have hhs2 := h2.readReg .hart_state _ rfl
  cases st with
  | Step_Pending_Interrupt i q =>
    rcases (hfacts : StepFacts (.Step_Pending_Interrupt i q) m2) with rfl | ⟨rfl, hpq, hS⟩
    · dsimp only
      obtain ⟨s3, he, h3⟩ := h2.handle_interrupt_M i
      have hn := handle_interrupt_nextPC_even m2 i .machine
      have h4 := h3.tickPC hn
      refine ⟨_, ?_, h4⟩
      step_simp [hp, hinc, hhs1, hrun, he, h3.readReg .hart_state _ rfl, h3.readReg .nextPC _ rfl,
        h4.readReg .PC _ rfl, h4.readReg .minstret_increment _ rfl, privToSail_machine]
    · dsimp only
      obtain ⟨s3, he, h3⟩ := h2.handle_interrupt_S hpq hS i
      have hn := handle_interrupt_nextPC_even m2 i .supervisor
      have h4 := h3.tickPC hn
      refine ⟨_, ?_, h4⟩
      step_simp [hp, hinc, hhs1, hrun, he, h3.readReg .hart_state _ rfl, h3.readReg .nextPC _ rfl,
        h4.readReg .PC _ rfl, h4.readReg .minstret_increment _ rfl, privToSail_supervisor]
  | Step_Fetch_Failure v e =>
    dsimp only
    obtain ⟨s3, he, h3⟩ := h2.handle_exception v e
    have hn := handle_exception_nextPC_even m2 v e
    have h4 := h3.tickPC hn
    refine ⟨_, ?_, h4⟩
    step_simp [hp, hinc, hhs1, hrun, he, h3.readReg .hart_state _ rfl, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
      h4.readReg .minstret_increment _ rfl, bits_of_virtaddr]
  | Step_Execute r w =>
    obtain ⟨hnr, htr⟩ := hfacts
    cases r with
    | Retire_Success =>
      dsimp only
      have hn := hnr (Or.inl rfl)
      have h4 := h2.tickPC hn
      cases hmi : m2.minstret_increment
      · have hmi' : (Arch_Model.tick_pc m2).minstret_increment = false := hmi
        refine ⟨_, ?_, by simp only [hmi', Bool.false_eq_true, ite_false, Bool.and_false]; exact h4⟩
        step_simp [hp, hinc, hhs1, hrun, hhs2, h2.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
          h4.readReg .minstret_increment _ rfl, Arch_Model.tick_pc, hmi]
      · have h5 := h4.setMinstret ((Arch_Model.tick_pc m2).csr.minstret + 1#64)
        have hmi' : (Arch_Model.tick_pc m2).minstret_increment = true := hmi
        refine ⟨_, ?_, by simp only [hmi', ite_true, Bool.and_true]; exact h5⟩
        step_simp [hp, hinc, hhs1, hrun, hhs2, h2.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
          h4.readReg .minstret_increment _ rfl, h4.readReg .minstret _ rfl, Arch_Model.tick_pc, hmi]
    | Enter_Wait wr =>
      cases wr
      dsimp only
      have hn := hnr (Or.inr rfl)
      have h4 := h2.tickPC hn
      cases hmi : m2.minstret_increment
      · have hmi' : (Arch_Model.tick_pc m2).minstret_increment = false := hmi
        refine ⟨_, ?_, by simp only [hmi', Arch_Model.wait_is_nop, Bool.false_eq_true, ite_false, Bool.and_false]; exact h4⟩
        step_simp [hp, hinc, hhs1, hrun, hhs2, h2.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
          h4.readReg .minstret_increment _ rfl, Arch_Model.tick_pc, hmi, wait_is_nop]
      · have h5 := h4.setMinstret ((Arch_Model.tick_pc m2).csr.minstret + 1#64)
        have hmi' : (Arch_Model.tick_pc m2).minstret_increment = true := hmi
        refine ⟨_, ?_, by simp only [hmi', Arch_Model.wait_is_nop, ite_true, Bool.and_true]; exact h5⟩
        step_simp [hp, hinc, hhs1, hrun, hhs2, h2.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
          h4.readReg .minstret_increment _ rfl, h4.readReg .minstret _ rfl, Arch_Model.tick_pc, hmi, wait_is_nop]
    | Trap p ctl pc =>
      dsimp only
      obtain ⟨hpe, ex, rfl⟩ := htr p ctl pc rfl
      simp only at hpe
      subst hpe
      obtain ⟨s3, he, h3⟩ := h2.exception_handler_trap ex pc
      have h3' := h3.setNextPC (Arch_Model.exception_handler m2 m2.priv (.CTL_TRAP ex) pc).1
      have hn : (Arch_Model.set_next_pc (Arch_Model.exception_handler m2 m2.priv (.CTL_TRAP ex) pc).2
          (Arch_Model.exception_handler m2 m2.priv (.CTL_TRAP ex) pc).1).nextPC.getLsbD 0 = false := by
        simp only [Arch_Model.set_next_pc, Arch_Model.exception_handler]
        unfold Arch_Model.trap_handler
        split <;> first | exact prepare_trap_vector_even _ _ _ | simp
      have h4 := h3'.tickPC hn
      refine ⟨_, ?_, h4⟩
      step_simp [hp, hinc, hhs1, hrun, he, h3.readReg .hart_state _ rfl, h3'.readReg .hart_state _ rfl,
        h3'.readReg .nextPC _ rfl, h4.readReg .PC _ rfl, h4.readReg .minstret_increment _ rfl,
        LeanRV64IMAC.Functions.set_next_pc]
    | Memory_Exception v e =>
      dsimp only
      obtain ⟨s3, he, h3⟩ := h2.handle_exception v e
      have hn := handle_exception_nextPC_even m2 v e
      have h4 := h3.tickPC hn
      refine ⟨_, ?_, h4⟩
      step_simp [hp, hinc, hhs1, hrun, he, h3.readReg .hart_state _ rfl, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
        h4.readReg .minstret_increment _ rfl, bits_of_virtaddr]
    | Illegal_Instruction =>
      dsimp only
      obtain ⟨s3, he, h3⟩ := h2.handle_exception (w.zeroExtend 64) .E_Illegal_Instr
      have he' : LeanRV64IMAC.Functions.handle_exception (BitVec.setWidth 64 w) (.E_Illegal_Instr ()) s2 =
          .ok () s3 := he
      have hn := handle_exception_nextPC_even m2 (w.zeroExtend 64) .E_Illegal_Instr
      have h4 := h3.tickPC hn
      refine ⟨_, ?_, h4⟩
      step_simp [hp, hinc, hhs1, hrun, he, h3.readReg .hart_state _ rfl, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
        h4.readReg .minstret_increment _ rfl, zero_extend, Sail.BitVec.zeroExtend, he']

/-- A step of the class is one the run can take (`StepAgree64`), given the decoders' coverage. -/
theorem StepOK64.agree (hc : StepOK64 a) (hdc : DecCov) : StepAgree64 a :=
  fun _ h n => h.try_step64 hc hdc n

end LIFTRV64Sail.Sail_Bridge
