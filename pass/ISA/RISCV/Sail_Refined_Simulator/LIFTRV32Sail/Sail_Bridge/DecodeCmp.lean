/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the compressed decoder (milestone M4: C)

For every 16-bit parcel, Sail's compressed decoder (`ext_decode_compressed`, which is
`encdec_compressed_backwards`, 26 patterns in a row) returns the image of `RV32_Arch_Model`'s
(`RV32_Arch_Model.ext_decode_compressed`) when Zca is on (`misa.C`), and `C_ILLEGAL` when it is off; the state
is kept. The proof is M2.4's (`Decode.lean`): split on bits 1..0 and 15..13, then on the fields the
patterns of that group compare (bit 12, bits 11..10 and 6..5, whether `rd`, `rs2` or an immediate is
0, whether `rd` is `sp`), until every comparison of both decoders is decided, and evaluate both by
`cdec_leaf`. Sail compares some fields that span several of these (bits 15..10, 15..12, 6..0, the
whole parcel for C.EBREAK); `c15_10_iff` and the others split them.
-/
import LIFTRV32Sail.Sail_Bridge.DecodeBase

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 40000000
set_option maxRecDepth 100000

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## Fields of a parcel that span several of `RV32_Arch_Model`'s fields -/

theorem c15_10_iff (w : BitVec 16) (c : BitVec 6) :
    (w.extractLsb 15 10 = c) ↔ (w.extractLsb 15 13 = c.extractLsb 5 3 ∧ w.extractLsb 12 12 = c.extractLsb 2 2 ∧
      w.extractLsb 11 10 = c.extractLsb 1 0) := by
  bv_fields

theorem c15_12_iff (w : BitVec 16) (c : BitVec 4) :
    (w.extractLsb 15 12 = c) ↔ (w.extractLsb 15 13 = c.extractLsb 3 1 ∧ w.extractLsb 12 12 = c.extractLsb 0 0) := by
  bv_fields

theorem c6_0_iff (w : BitVec 16) (c : BitVec 7) :
    (w.extractLsb 6 0 = c) ↔ (w.extractLsb 6 2 = c.extractLsb 6 2 ∧ w.extractLsb 1 0 = c.extractLsb 1 0) := by
  bv_fields

theorem cword_iff (w c : BitVec 16) :
    (w = c) ↔ (w.extractLsb 15 13 = c.extractLsb 15 13 ∧ w.extractLsb 12 12 = c.extractLsb 12 12 ∧
      w.extractLsb 11 7 = c.extractLsb 11 7 ∧ w.extractLsb 6 2 = c.extractLsb 6 2 ∧
      w.extractLsb 1 0 = c.extractLsb 1 0) := by
  bv_fields

/-! ## Sail's helpers, closed -/

theorem encdec_creg_backwards_eq (r : BitVec 3) : encdec_creg_backwards r = cregidx.Cregidx r := rfl
theorem encdec_creg_backwards_matches_eq (r : BitVec 3) : encdec_creg_backwards_matches r = true := rfl
theorem sail_sp_eq : LeanRV32IMC.Functions.sp = regidx.Regidx 2#5 := rfl
theorem sail_zreg_eq : LeanRV32IMC.Functions.zreg = regidx.Regidx 0#5 := rfl

theorem cbv2_cases (b : BitVec 2) : b = 0#2 ∨ b = 1#2 ∨ b = 2#2 ∨ b = 3#2 := by
  revert b; decide

theorem cbv1_cases (b : BitVec 1) : b = 0#1 ∨ b = 1#1 := by
  revert b; decide

/-- Evaluate both compressed decoders on one case. `args` are the case's facts and the `Rel` lemma. -/
syntax "cdec_leaf" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| cdec_leaf [$args,*]) => `(tactic| simp [encdec_compressed_backwards, Sail.BitVec.extractLsb,
      estate_pure_bind, ite_app, regidx_beq, bne, sail_zreg_eq, sail_sp_eq, encdec_reg_backwards_eq,
      encdec_reg_backwards_pure, encdec_reg_backwards_matches_eq, encdec_creg_backwards_eq,
      encdec_creg_backwards_matches_eq, bind, EStateM.bind, pure, EStateM.pure, RV32_Arch_Model.ext_decode_compressed,
      Instr.toSail, LeanRV32IMC.Functions.xlen, LeanRV32IMC.Functions.not, c15_10_iff, c15_12_iff, c6_0_iff,
      cword_iff, $args,*])

/-- The statement for one parcel with Zca on. -/
def DecCOK (s : St) (w : BitVec 16) : Prop :=
  encdec_compressed_backwards w s = EStateM.Result.ok (Instr.toSail (RV32_Arch_Model.ext_decode_compressed w)) s

set_option hygiene false in
/-- One case, with every hypothesis in scope. -/
macro "cdl" : tactic => `(tactic| cdec_leaf [DecCOK, *, hcz])

set_option hygiene false in
/-- The 8 values of funct3 (bits 15..13). -/
macro "f3cases" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 15 13) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- Bits 1..0 = 0b00: C.ADDI4SPN (a nonzero immediate), C.LW, C.SW; else illegal. -/
theorem decC_0 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 0#2) :
    DecCOK s w := by
  f3cases
  · by_cases hnz : @Eq _ (w.extractLsb 10 7 ++ (w.extractLsb 12 11 ++ (w.extractLsb 5 5 ++ w.extractLsb 6 6))) 0#8 <;>
      cdl
  all_goals cdl

/-- Bits 1..0 = 0b01: C.NOP, C.ADDI, C.JAL, C.LI, C.ADDI16SP, C.LUI, C.SRLI, C.SRAI, C.ANDI, C.SUB, C.XOR,
C.OR, C.AND, C.J, C.BEQZ, C.BNEZ; else illegal. -/
theorem decC_1 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 1#2) :
    DecCOK s w := by
  f3cases
  · by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  · cdl
  · cdl
  · by_cases hrd : w.extractLsb 11 7 = 2#5 <;>
    by_cases hnz : @Eq _ (w.extractLsb 12 12 ++ (w.extractLsb 4 3 ++ (w.extractLsb 5 5 ++ (w.extractLsb 2 2 ++
      w.extractLsb 6 6)))) 0#6 <;>
    by_cases him : @Eq _ (w.extractLsb 12 12 ++ w.extractLsb 6 2) 0#6 <;> cdl
  · rcases cbv2_cases (w.extractLsb 11 10) with h1 | h1 | h1 | h1 <;>
    rcases cbv2_cases (w.extractLsb 6 5) with h2 | h2 | h2 | h2 <;>
    rcases cbv1_cases (w.extractLsb 12 12) with hb | hb <;> cdl
  all_goals cdl

/-- Bits 1..0 = 0b10: C.SLLI, C.LWSP, C.JR, C.MV, C.EBREAK, C.JALR, C.ADD, C.SWSP; else illegal. -/
theorem decC_2 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 2#2) :
    DecCOK s w := by
  f3cases
  · rcases cbv1_cases (w.extractLsb 12 12) with hb | hb <;> cdl
  · cdl
  · by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  · cdl
  · rcases cbv1_cases (w.extractLsb 12 12) with hb | hb <;> by_cases hrs : w.extractLsb 6 2 = 0#5 <;>
    by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  all_goals cdl

/-- Bits 1..0 = 0b11 (a 32-bit instruction's low half): no pattern, illegal. -/
theorem decC_3 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 3#2) :
    DecCOK s w := by
  cdl

/-- With Zca off, no pattern matches: `C_ILLEGAL`. -/
theorem decC_off (hcz : currentlyEnabled .Ext_Zca s = .ok false s) (w : BitVec 16) :
    encdec_compressed_backwards w s = EStateM.Result.ok (instruction.C_ILLEGAL w) s := by
  cdec_leaf [hcz]

/-- **The compressed decoder lemma.** Under `Rel`, on every 16-bit parcel, Sail's
`ext_decode_compressed` returns the image of `RV32_Arch_Model.ext_decode_compressed` when Zca is on, and
`C_ILLEGAL` when it is off; the state is kept. -/
theorem ext_decode_compressed_eq (h : Rel a s) (w : BitVec 16) :
    LeanRV32IMC.Functions.ext_decode_compressed w s =
      EStateM.Result.ok (Instr.toSail (if RV32_Arch_Model.currentlyEnabled a .Ext_Zca then RV32_Arch_Model.ext_decode_compressed w
        else .C_ILLEGAL w)) s := by
  have hcz := h.cE_Zca
  unfold LeanRV32IMC.Functions.ext_decode_compressed
  cases hz : RV32_Arch_Model.currentlyEnabled a .Ext_Zca
  · rw [hz] at hcz; simp only [Bool.false_eq_true, ite_false, Instr.toSail]; exact decC_off hcz w
  · rw [hz] at hcz
    simp only [ite_true]
    rcases cbv2_cases (w.extractLsb 1 0) with hop | hop | hop | hop
    · exact decC_0 hcz w hop
    · exact decC_1 hcz w hop
    · exact decC_2 hcz w hop
    · exact decC_3 hcz w hop

end LIFTRV32Sail.Sail_Bridge
