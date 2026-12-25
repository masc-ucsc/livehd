/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: jumps, branches and FENCE

`ExecRel a s i` for JAL, JALR, the six branches and FENCE.

Sail's `jump_to` asserts that bit 0 of the target is 0; the assertion failing is an error of the
model, not a trap. So JAL and the branches have one side condition: the target is even (the pc
is even by `Inv.pc0`, and a decoded offset is even, so this holds for every decoded instruction:
`jal_target_even`). JALR clears bit 0 itself. A target that is only 2-aligned while C is off is a
misaligned-fetch trap in both models (`Memory_Exception`), and the lemmas cover it too.
-/
import LIFTRV32Sail.Sail_Bridge.ExecAlu

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- Sail's `jump_to` under `Rel`, on an even target: a misaligned-fetch trap when bit 1 is set
and C is off, else `nextPC` takes the target. -/
theorem Rel.jump_to (h : Rel a s) (t : BitVec 32) (ht : t[0] = false) :
    LeanRV32IMC.Functions.jump_to t s =
      if (RV32_Arch_Model.access t 1 == 1#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = true then
        EStateM.Result.ok (ExecutionResult.Memory_Exception (.Virtaddr t, .E_Fetch_Addr_Align ())) s
      else EStateM.Result.ok (ExecutionResult.Retire_Success ()) (s.setReg .nextPC t) := by
  have hz := h.cE_Zca
  cases hc : RV32_Arch_Model.currentlyEnabled a .Ext_Zca <;> rw [hc] at hz <;> cases hb : t[1] <;>
  sail_simp [hb, hz, LeanRV32IMC.Functions.jump_to, ext_control_check_pc, set_next_pc, ht]

/-- `RV32_Arch_Model`'s `jump_to`, in the same form. -/
theorem arch_jump_to (t : BitVec 32) :
    RV32_Arch_Model.jump_to a t =
      if (RV32_Arch_Model.access t 1 == 1#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = true then
        (RV32_Arch_Model.ExecutionResult.Memory_Exception t .E_Fetch_Addr_Align, a)
      else (.Retire_Success, RV32_Arch_Model.set_next_pc a t) := rfl

/-- The jump lemmas' common end: the trap leaves the state; success writes `nextPC` and then the
link register. -/
theorem jump_link_rel (h : Rel a s) (t : BitVec 32) (rd : BitVec 5) (link : BitVec 32) :
    Rel (RV32_Arch_Model.wX_bits (RV32_Arch_Model.set_next_pc a t) rd link) (setX (s.setReg .nextPC t) rd.toNat link) ∧
      Frame s (setX (s.setReg .nextPC t) rd.toNat link) :=
  ⟨(h.setNextPC t).wX rd link, (Frame.setModeled s .nextPC t (Or.inl rfl)).trans (Frame.wX _ rd link)⟩

theorem exec_JAL (h : Rel a s) (imm : BitVec 21) (rd : BitVec 5)
    (ht : (a.pc + imm.signExtend 32)[0] = false) : ExecRel a s (.JAL imm rd) := by
  have hj := h.jump_to _ ht
  rw [execRel_hand]
  simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JAL, arch_jump_to] at hj ⊢
  split at hj
  · next hc =>
    simp only [hc, ite_true]
    refine ⟨s, ?_, h, Frame.refl s⟩
    sail_simp [Instr.toSail, execute, execute_JAL, get_next_pc, h.readReg .nextPC _ rfl,
      h.readReg .PC _ rfl, sign_extend, Sail.BitVec.signExtend, hj, resToSail, excToSail]
  · next hc =>
    simp only [hc]
    obtain ⟨hr, hf⟩ := jump_link_rel h (a.pc + imm.signExtend 32) rd a.nextPC
    refine ⟨_, ?_, hr, hf⟩
    sail_simp [Instr.toSail, execute, execute_JAL, get_next_pc, h.readReg .nextPC _ rfl,
      h.readReg .PC _ rfl, sign_extend, Sail.BitVec.signExtend, hj, wX_bits_eq, resToSail]

/-- Sail's `update t 0 0` is `RV32_Arch_Model`'s `updateSubrange t 0 0 0`. -/
theorem update0_eq (t : BitVec 32) : Sail.BitVec.update t 0 0#1 = RV32_Arch_Model.updateSubrange t 0 0 0#1 := by
  simp [Sail.BitVec.update, Sail.BitVec.updateSubrange', RV32_Arch_Model.updateSubrange, BitVec.and_comm]

/-- Clearing bit 0 clears bit 0. -/
theorem update0_bit0 (t : BitVec 32) : (RV32_Arch_Model.updateSubrange t 0 0 0#1)[0] = false := by
  simp [RV32_Arch_Model.updateSubrange]

theorem exec_JALR (h : Rel a s) (imm : BitVec 12) (rs1 rd : BitVec 5) : ExecRel a s (.JALR imm rs1 rd) := by
  have hj := h.jump_to _ (update0_bit0 (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32))
  rw [execRel_hand]
  simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JALR, arch_jump_to] at hj ⊢
  split at hj
  · next hc =>
    simp only [hc, ite_true]
    refine ⟨s, ?_, h, Frame.refl s⟩
    sail_simp [Instr.toSail, execute, execute_JALR, update_elp_state, h.cE_Zicfilp, get_next_pc,
      h.readReg .nextPC _ rfl, h.rX_bits, sign_extend, Sail.BitVec.signExtend, update0_eq, hj, resToSail,
      excToSail]
  · next hc =>
    simp only [hc]
    obtain ⟨hr, hf⟩ := jump_link_rel h (RV32_Arch_Model.updateSubrange (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) 0 0 0#1) rd
      a.nextPC
    refine ⟨_, ?_, hr, hf⟩
    sail_simp [Instr.toSail, execute, execute_JALR, update_elp_state, h.cE_Zicfilp, get_next_pc,
      h.readReg .nextPC _ rfl, h.rX_bits, sign_extend, Sail.BitVec.signExtend, update0_eq, hj, wX_bits_eq,
      resToSail]

theorem exec_BTYPE (h : Rel a s) (imm : BitVec 13) (rs2 rs1 : BitVec 5) (op : RV32_Arch_Model.bop)
    (ht : (a.pc + imm.signExtend 32)[0] = false) : ExecRel a s (.BTYPE imm rs2 rs1 op) := by
  have hj := h.jump_to _ ht
  rw [execRel_hand]
  simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_BTYPE, arch_jump_to] at hj ⊢
  split at hj
  · next hc =>
    cases op <;>
    · simp only [hc, ite_true]
      split
      · next hT =>
        refine ⟨s, ?_, h, Frame.refl s⟩
        sail_simp [Instr.toSail, bopToSail, execute, execute_BTYPE, h.rX_bits, h.readReg .PC _ rfl,
          sign_extend, Sail.BitVec.signExtend, hj, resToSail, excToSail, zopz0zI_u_eq, zopz0zKzJ_u_eq,
          zopz0zI_s, zopz0zKzJ_s, hT]
      · next hT =>
        refine ⟨s, ?_, h, Frame.refl s⟩
        sail_simp [Instr.toSail, bopToSail, execute, execute_BTYPE, h.rX_bits, h.readReg .PC _ rfl,
          sign_extend, Sail.BitVec.signExtend, hj, resToSail, excToSail, zopz0zI_u_eq, zopz0zKzJ_u_eq,
          zopz0zI_s, zopz0zKzJ_s, hT]
  · next hc =>
    cases op <;>
    · simp only [hc]
      split
      · next hT =>
        refine ⟨_, ?_, h.setNextPC _, Frame.setModeled s .nextPC _ (Or.inl rfl)⟩
        sail_simp [Instr.toSail, bopToSail, execute, execute_BTYPE, h.rX_bits, h.readReg .PC _ rfl,
          sign_extend, Sail.BitVec.signExtend, hj, resToSail, excToSail, zopz0zI_u_eq, zopz0zKzJ_u_eq,
          zopz0zI_s, zopz0zKzJ_s, hT]
      · next hT =>
        refine ⟨s, ?_, h, Frame.refl s⟩
        sail_simp [Instr.toSail, bopToSail, execute, execute_BTYPE, h.rX_bits, h.readReg .PC _ rfl,
          sign_extend, Sail.BitVec.signExtend, hj, resToSail, excToSail, zopz0zI_u_eq, zopz0zKzJ_u_eq,
          zopz0zI_s, zopz0zKzJ_s, hT]

/-- FIOM is never active here: `menvcfg` and `senvcfg` are 0. -/
theorem Rel.is_fiom_active (h : Rel a s) : LeanRV32IMC.Functions.is_fiom_active () s = EStateM.Result.ok false s := by
  have hp := h.readReg .cur_privilege _ rfl
  cases hpa : a.priv <;> simp only [hpa, privToSail] at hp <;>
  sail_simp [LeanRV32IMC.Functions.is_fiom_active, hp, h.readReg .menvcfg _ rfl, h.readReg .senvcfg _ rfl,
    _get_MEnvcfg_FIOM, _get_SEnvcfg_FIOM, Sail.BitVec.extractLsb]

theorem exec_FENCE (h : Rel a s) (pred succ : BitVec 4) : ExecRel a s (.FENCE pred succ) := by
  rw [execRel_hand]
  refine ⟨s, ?_, h, Frame.refl s⟩
  sail_simp [Instr.toSail, execute, execute_FENCE, h.is_fiom_active, effective_fence_set, RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand,
    RV32_Arch_Model.execute_FENCE, resToSail, Sail.ConcurrencyInterfaceV1.sail_barrier, PreSail.ConcurrencyInterfaceV1.sail_barrier]

end LIFTRV32Sail.Sail_Bridge
