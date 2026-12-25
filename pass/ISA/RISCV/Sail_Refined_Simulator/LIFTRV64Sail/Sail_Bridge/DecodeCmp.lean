/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the compressed decoder

For every 16-bit parcel, Sail's compressed decoder (`ext_decode_compressed`, which is `encdec_compressed_backwards`,
29 attempts in a row, each asking `currentlyEnabled Ext_Zca`) returns the image of `RV64_Arch_Model`'s
(`RV64_Arch_Model.ext_decode_compressed`) when Zca is on, and `C_ILLEGAL` when it is off; the state is kept. The proof is
route 1's RV32 one (`LIFTRV32Sail/Sail_Bridge/DecodeCmp.lean`): split on bits 1..0 and 15..13, then on the fields the
patterns of that group compare (bit 12, bits 11..10 and 6..5, whether `rd`, `rs2` or an immediate is 0, whether `rd`
is `sp`), until every comparison of both decoders is decided, and evaluate both by `cdec64_leaf`. Sail compares some
fields that span several of these (bits 15..10, 15..12, 6..0, the whole parcel for C.EBREAK); `c15_10_iff` and the
others split them.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.DecodeBase

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 40000000
set_option maxRecDepth 100000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-- The compressed decoder theorem's statement for one parcel with Zca on. -/
def DecCOK (s : St) (w : BitVec 16) : Prop :=
  encdec_compressed_backwards w s = EStateM.Result.ok (Instr.toSail (RV64_Arch_Model.ext_decode_compressed w)) s

namespace Dec

variable {m : RV64_Arch_Model.Machine} {s : St}

/-! ## Fields of a parcel that span several of `RV64_Arch_Model`'s fields -/

theorem c15_10_iff (w : BitVec 16) (c : BitVec 6) :
    (w.extractLsb 15 10 = c) ↔ (w.extractLsb 15 13 = c.extractLsb 5 3 ∧ w.extractLsb 12 12 = c.extractLsb 2 2 ∧
      w.extractLsb 11 10 = c.extractLsb 1 0) := by
  bv_fields64

theorem c15_12_iff (w : BitVec 16) (c : BitVec 4) :
    (w.extractLsb 15 12 = c) ↔ (w.extractLsb 15 13 = c.extractLsb 3 1 ∧ w.extractLsb 12 12 = c.extractLsb 0 0) := by
  bv_fields64

theorem c6_0_iff (w : BitVec 16) (c : BitVec 7) :
    (w.extractLsb 6 0 = c) ↔ (w.extractLsb 6 2 = c.extractLsb 6 2 ∧ w.extractLsb 1 0 = c.extractLsb 1 0) := by
  bv_fields64

theorem cword_iff (w c : BitVec 16) :
    (w = c) ↔ (w.extractLsb 15 13 = c.extractLsb 15 13 ∧ w.extractLsb 12 12 = c.extractLsb 12 12 ∧
      w.extractLsb 11 7 = c.extractLsb 11 7 ∧ w.extractLsb 6 2 = c.extractLsb 6 2 ∧
      w.extractLsb 1 0 = c.extractLsb 1 0) := by
  bv_fields64

/-! ## Sail's helpers, closed -/

theorem encdec_creg_backwards_eq (r : BitVec 3) : encdec_creg_backwards r = cregidx.Cregidx r := rfl
theorem encdec_creg_backwards_matches_eq (r : BitVec 3) : encdec_creg_backwards_matches r = true := rfl
theorem sail_sp_eq : LeanRV64IMAC.Functions.sp = regidx.Regidx 2#5 := rfl
theorem sail_zreg_eq : LeanRV64IMAC.Functions.zreg = regidx.Regidx 0#5 := rfl

/-- Evaluate both compressed decoders on one case. `args` are the case's facts and the Zca equation. -/
syntax "cdec64_leaf" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| cdec64_leaf [$args,*]) => `(tactic| simp [encdec_compressed_backwards, Sail.BitVec.extractLsb,
      estate_pure_bind, ite_app, regidx_beq, bne, sail_zreg_eq, sail_sp_eq, encdec_reg_backwards_eq,
      encdec_reg_backwards_pure, encdec_reg_backwards_matches_eq, encdec_creg_backwards_eq,
      encdec_creg_backwards_matches_eq, bind, EStateM.bind, pure, EStateM.pure, RV64_Arch_Model.ext_decode_compressed,
      Instr.toSail, LeanRV64IMAC.Functions.xlen, LeanRV64IMAC.Functions.not, c15_10_iff, c15_12_iff, c6_0_iff,
      cword_iff, $args,*])

set_option hygiene false in
/-- One case, with every hypothesis in scope. -/
macro "cdl" : tactic => `(tactic| cdec64_leaf [DecCOK, *, hcz])

set_option hygiene false in
/-- The 8 values of funct3 (bits 15..13). -/
macro "cf3cases" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 15 13) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- Bits 1..0 = 0b00: C.ADDI4SPN (a nonzero immediate), C.LW, C.LD, C.SW, C.SD; else illegal. -/
theorem decC_0 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 0#2) :
    DecCOK s w := by
  cf3cases
  · by_cases hnz : @Eq _ (w.extractLsb 10 7 ++ (w.extractLsb 12 11 ++ (w.extractLsb 5 5 ++ w.extractLsb 6 6))) 0#8 <;>
      cdl
  all_goals cdl

/-- Bits 1..0 = 0b01: C.NOP, C.ADDI, C.ADDIW, C.LI, C.ADDI16SP, C.LUI, C.SRLI, C.SRAI, C.ANDI, C.SUB, C.XOR, C.OR,
C.AND, C.SUBW, C.ADDW, C.J, C.BEQZ, C.BNEZ; else illegal. -/
theorem decC_1 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 1#2) :
    DecCOK s w := by
  cf3cases
  · by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  · by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  · cdl
  · by_cases hrd : w.extractLsb 11 7 = 2#5 <;>
    by_cases hnz : @Eq _ (w.extractLsb 12 12 ++ (w.extractLsb 4 3 ++ (w.extractLsb 5 5 ++ (w.extractLsb 2 2 ++
      w.extractLsb 6 6)))) 0#6 <;>
    by_cases him : @Eq _ (w.extractLsb 12 12 ++ w.extractLsb 6 2) 0#6 <;> cdl
  · rcases bv2_cases (w.extractLsb 11 10) with h1 | h1 | h1 | h1 <;>
    rcases bv2_cases (w.extractLsb 6 5) with h2 | h2 | h2 | h2 <;>
    rcases bv1_cases (w.extractLsb 12 12) with hb | hb <;> cdl
  all_goals cdl

/-- Bits 1..0 = 0b10: C.SLLI, C.LWSP, C.LDSP, C.JR, C.MV, C.EBREAK, C.JALR, C.ADD, C.SWSP, C.SDSP; else illegal. -/
theorem decC_2 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 2#2) :
    DecCOK s w := by
  cf3cases
  · cdl
  · cdl
  · by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  · by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  · rcases bv1_cases (w.extractLsb 12 12) with hb | hb <;> by_cases hrs : w.extractLsb 6 2 = 0#5 <;>
    by_cases hrd : w.extractLsb 11 7 = 0#5 <;> cdl
  all_goals cdl

/-- Bits 1..0 = 0b11 (a 32-bit instruction's low half): no pattern, illegal. -/
theorem decC_3 (hcz : currentlyEnabled .Ext_Zca s = .ok true s) (w : BitVec 16) (hop : w.extractLsb 1 0 = 3#2) :
    DecCOK s w := by
  cdl

/-- With Zca off, no pattern matches: `C_ILLEGAL`. -/
theorem decC_off (hcz : currentlyEnabled .Ext_Zca s = .ok false s) (w : BitVec 16) :
    encdec_compressed_backwards w s = EStateM.Result.ok (instruction.C_ILLEGAL w) s := by
  cdec64_leaf [hcz]

end Dec

variable {m : RV64_Arch_Model.Machine} {s : St}

/-- **The compressed decoder theorem.** Under `DecRegs`, on every 16-bit parcel, Sail's `ext_decode_compressed`
returns the image of `RV64_Arch_Model.ext_decode_compressed` when Zca is on, and `C_ILLEGAL` when it is off; the state is
kept. -/
theorem ext_decode_compressed_eq (h : DecRegs m s) (w : BitVec 16) :
    LeanRV64IMAC.Functions.ext_decode_compressed w s =
      EStateM.Result.ok (Instr.toSail (if RV64_Arch_Model.currentlyEnabled m .Ext_Zca then RV64_Arch_Model.ext_decode_compressed w
        else .C_ILLEGAL w)) s := by
  have hcz := Dec.cE_Zca h
  unfold LeanRV64IMAC.Functions.ext_decode_compressed
  cases hz : RV64_Arch_Model.currentlyEnabled m .Ext_Zca
  · rw [hz] at hcz; simp only [Bool.false_eq_true, ite_false, Instr.toSail]; exact Dec.decC_off hcz w
  · rw [hz] at hcz
    simp only [ite_true]
    rcases Dec.bv2_cases (w.extractLsb 1 0) with hop | hop | hop | hop
    · exact Dec.decC_0 hcz w hop
    · exact Dec.decC_1 hcz w hop
    · exact Dec.decC_2 hcz w hop
    · exact Dec.decC_3 hcz w hop

/-- With Zca on, every parcel (a compressed one, `RV64_Arch_Model.isRVC`, among them) decodes as `RV64_Arch_Model`'s. -/
theorem ext_decode_compressed_eq_on (h : DecRegs m s) (hz : RV64_Arch_Model.currentlyEnabled m .Ext_Zca = true)
    (w : BitVec 16) :
    LeanRV64IMAC.Functions.ext_decode_compressed w s =
      EStateM.Result.ok (Instr.toSail (RV64_Arch_Model.ext_decode_compressed w)) s := by
  rw [ext_decode_compressed_eq h w, hz]; rfl

/-- With Zca off, every parcel decodes as `C_ILLEGAL` and the state is kept: Sail's `run_hart_active` then drops
the decoded instruction and returns `Illegal_Instruction`, as `RV64_Arch_Model.run_hart_active` does without decoding. -/
theorem ext_decode_compressed_eq_off (h : DecRegs m s) (hz : RV64_Arch_Model.currentlyEnabled m .Ext_Zca = false)
    (w : BitVec 16) :
    LeanRV64IMAC.Functions.ext_decode_compressed w s = EStateM.Result.ok (instruction.C_ILLEGAL w) s := by
  rw [ext_decode_compressed_eq h w, hz]; rfl

end LIFTRV64Sail.Sail_Bridge
