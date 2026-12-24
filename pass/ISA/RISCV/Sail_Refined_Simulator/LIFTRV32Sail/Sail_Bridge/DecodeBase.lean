/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the decoder's building blocks

Sail's decoder (`encdec_backwards`) tries its patterns in a row: each attempt reads the word's
fields, compares some with constants, and returns `some instruction` or `none`. `RV32_Arch_Model`'s decoder
(`RV32_Arch_Model.ext_decode`) is one `match` on the opcode, then on the funct fields. The decoder lemma
(`Decode.lean`) splits on the opcode and the funct fields until every comparison of both decoders
is decided, and `dec_leaf` then evaluates both decoders on that case.

This module holds what `dec_leaf` needs:
- the helpers Sail's attempts call, in closed form (`encdec_reg_backwards` never fails: the E base
  is off);
- Sail's comparisons of fields that span several of `RV32_Arch_Model`'s fields (the whole word, bits 19..0
  and 14..0) refuted when the opcode differs, and split into fields when it does not;
- the sub-fields of funct3 Sail reads (bits 14..14, 14..13, 13..12, 12..12) as sub-fields of
  funct3;
- the immediates Sail assembles right to left and `RV32_Arch_Model` left to right (JAL, the branches);
- the case splits: the 32 opcodes whose low bits are 0b11, the 8 values of a 3-bit field.
-/
import LIFTRV32Sail.Sail_Bridge.Norm

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

/-! ## Sail's helpers, closed -/

theorem extractLsb_full5 (r : BitVec 5) : r.extractLsb 4 0 = r := by
  apply BitVec.eq_of_toNat_eq
  simp [BitVec.extractLsb, BitVec.extractLsb']

theorem encdec_reg_backwards_eq (r : BitVec 5) (s : St) :
    encdec_reg_backwards r s = EStateM.Result.ok (regidx.Regidx r) s := by
  simp [encdec_reg_backwards, LeanRV32IMC.Functions.base_E_enabled, LeanRV32IMC.Functions.not,
    Sail.BitVec.extractLsb, pure, EStateM.pure, LeanRV32IMC.Functions.regidx_bit_width, extractLsb_full5]

/-- The same as an action: `pure`. -/
theorem encdec_reg_backwards_pure (r : BitVec 5) :
    (encdec_reg_backwards r : SailM regidx) = pure (regidx.Regidx r) := by
  funext s; exact encdec_reg_backwards_eq r s

/-- Sail's derived `==` on register indices compares the indices. -/
theorem regidx_beq (a b : BitVec 5) : (regidx.Regidx a == regidx.Regidx b) = (a == b) := rfl

theorem encdec_reg_backwards_matches_eq (r : BitVec 5) : encdec_reg_backwards_matches r = true := by
  simp [encdec_reg_backwards_matches, LeanRV32IMC.Functions.base_E_enabled, LeanRV32IMC.Functions.not]

/-! ## Fields that span several of `RV32_Arch_Model`'s fields -/

/-- `toNat` and `omega`, for statements about fields of a word. -/
macro "bv_fields" : tactic => `(tactic| (
  simp only [BitVec.toNat_eq, BitVec.extractLsb_toNat, Nat.shiftRight_eq_div_pow, ne_eq] at *
  omega))

theorem word_eq_false (w c : BitVec 32) (h : w.extractLsb 6 0 ≠ c.extractLsb 6 0) : (w = c) = False := by
  simp only [eq_iff_iff, iff_false]; intro he; subst he; exact h rfl

theorem ex19_0_eq_false (w : BitVec 32) (c : BitVec 20) (h : w.extractLsb 6 0 ≠ c.extractLsb 6 0) :
    (w.extractLsb 19 0 = c) = False := by
  simp only [eq_iff_iff, iff_false]; intro he; apply h; subst he; bv_fields

theorem ex14_0_eq_false (w : BitVec 32) (c : BitVec 15) (h : w.extractLsb 6 0 ≠ c.extractLsb 6 0) :
    (w.extractLsb 14 0 = c) = False := by
  simp only [eq_iff_iff, iff_false]; intro he; apply h; subst he; bv_fields

theorem ex19_0_iff (w : BitVec 32) (c : BitVec 20) :
    (w.extractLsb 19 0 = c) ↔ (w.extractLsb 19 15 = c.extractLsb 19 15 ∧ w.extractLsb 14 12 = c.extractLsb 14 12 ∧
      w.extractLsb 11 7 = c.extractLsb 11 7 ∧ w.extractLsb 6 0 = c.extractLsb 6 0) := by
  bv_fields

theorem ex14_0_iff (w : BitVec 32) (c : BitVec 15) :
    (w.extractLsb 14 0 = c) ↔ (w.extractLsb 14 12 = c.extractLsb 14 12 ∧ w.extractLsb 11 7 = c.extractLsb 11 7 ∧
      w.extractLsb 6 0 = c.extractLsb 6 0) := by
  bv_fields

theorem word_iff (w c : BitVec 32) :
    (w = c) ↔ (w.extractLsb 31 25 = c.extractLsb 31 25 ∧ w.extractLsb 24 20 = c.extractLsb 24 20 ∧
      w.extractLsb 19 15 = c.extractLsb 19 15 ∧ w.extractLsb 14 12 = c.extractLsb 14 12 ∧
      w.extractLsb 11 7 = c.extractLsb 11 7 ∧ w.extractLsb 6 0 = c.extractLsb 6 0) := by
  bv_fields

theorem word_iff' (w c : BitVec 32) :
    (w = c) ↔ (w.extractLsb 31 20 = c.extractLsb 31 20 ∧ w.extractLsb 19 15 = c.extractLsb 19 15 ∧
      w.extractLsb 14 12 = c.extractLsb 14 12 ∧ w.extractLsb 11 7 = c.extractLsb 11 7 ∧
      w.extractLsb 6 0 = c.extractLsb 6 0) := by
  bv_fields

/-- The decoder lemma's statement for one word: Sail's decoder returns the image of `RV32_Arch_Model`'s, and
keeps the state. -/
def DecOK (a : RV32_Arch_Model.Machine) (s : St) (w : BitVec 32) : Prop :=
  encdec_backwards w s = EStateM.Result.ok (Instr.toSail (RV32_Arch_Model.ext_decode a w)) s

/-! ## Sub-fields of funct3 -/

theorem ex14_14 (w : BitVec 32) : w.extractLsb 14 14 = (w.extractLsb 14 12).extractLsb 2 2 := by bv_fields
theorem ex14_13 (w : BitVec 32) : w.extractLsb 14 13 = (w.extractLsb 14 12).extractLsb 2 1 := by bv_fields
theorem ex13_12 (w : BitVec 32) : w.extractLsb 13 12 = (w.extractLsb 14 12).extractLsb 1 0 := by bv_fields
theorem ex12_12 (w : BitVec 32) : w.extractLsb 12 12 = (w.extractLsb 14 12).extractLsb 0 0 := by bv_fields

/-! ## Immediates Sail assembles right to left -/

theorem toNat_append' {n m : Nat} (x : BitVec n) (y : BitVec m) : (x ++ y).toNat = x.toNat * 2 ^ m + y.toNat := by
  rw [BitVec.toNat_append, ← Nat.shiftLeft_add_eq_or_of_lt y.isLt, Nat.shiftLeft_eq]

/-- JAL's offset: Sail's form (as the generated decoder writes it) is `RV32_Arch_Model`'s. -/
theorem jal_imm (w : BitVec 32) :
    (((Sail.BitVec.extractLsb w 31 31 : BitVec 1) +++ ((Sail.BitVec.extractLsb w 19 12 : BitVec 8) +++
      ((Sail.BitVec.extractLsb w 20 20 : BitVec 1) +++ ((Sail.BitVec.extractLsb w 30 25 : BitVec 6) +++
      ((Sail.BitVec.extractLsb w 24 21 : BitVec 4) +++ 0#1))))) : BitVec 21) =
    w.extractLsb 31 31 ++ w.extractLsb 19 12 ++ w.extractLsb 20 20 ++ w.extractLsb 30 25 ++ w.extractLsb 24 21 ++
      0#1 := by
  simp only [Sail.BitVec.extractLsb, BitVec.toNat_eq, toNat_append', BitVec.extractLsb_toNat, Nat.shiftRight_eq_div_pow]
  omega

/-- The branches' offset, the same way. -/
theorem btype_imm (w : BitVec 32) :
    (((Sail.BitVec.extractLsb w 31 31 : BitVec 1) +++ ((Sail.BitVec.extractLsb w 7 7 : BitVec 1) +++
      ((Sail.BitVec.extractLsb w 30 25 : BitVec 6) +++ ((Sail.BitVec.extractLsb w 11 8 : BitVec 4) +++ 0#1)))) :
      BitVec 13) =
    w.extractLsb 31 31 ++ w.extractLsb 7 7 ++ w.extractLsb 30 25 ++ w.extractLsb 11 8 ++ 0#1 := by
  simp only [Sail.BitVec.extractLsb, BitVec.toNat_eq, toNat_append', BitVec.extractLsb_toNat, Nat.shiftRight_eq_div_pow]
  omega

/-! ## Case splits -/

theorem bv3_cases (f : BitVec 3) :
    f = 0#3 ∨ f = 1#3 ∨ f = 2#3 ∨ f = 3#3 ∨ f = 4#3 ∨ f = 5#3 ∨ f = 6#3 ∨ f = 7#3 := by
  revert f; decide

/-- The 32 opcodes of a 32-bit instruction (low bits 0b11). -/
theorem op_cases (x : BitVec 7) (h : x.extractLsb 1 0 = 3#2) :
    x = 0x03#7 ∨ x = 0x07#7 ∨ x = 0x0B#7 ∨ x = 0x0F#7 ∨ x = 0x13#7 ∨ x = 0x17#7 ∨ x = 0x1B#7 ∨ x = 0x1F#7 ∨
    x = 0x23#7 ∨ x = 0x27#7 ∨ x = 0x2B#7 ∨ x = 0x2F#7 ∨ x = 0x33#7 ∨ x = 0x37#7 ∨ x = 0x3B#7 ∨ x = 0x3F#7 ∨
    x = 0x43#7 ∨ x = 0x47#7 ∨ x = 0x4B#7 ∨ x = 0x4F#7 ∨ x = 0x53#7 ∨ x = 0x57#7 ∨ x = 0x5B#7 ∨ x = 0x5F#7 ∨
    x = 0x63#7 ∨ x = 0x67#7 ∨ x = 0x6B#7 ∨ x = 0x6F#7 ∨ x = 0x73#7 ∨ x = 0x77#7 ∨ x = 0x7B#7 ∨ x = 0x7F#7 := by
  simp only [BitVec.toNat_eq, BitVec.extractLsb_toNat, Nat.shiftRight_eq_div_pow] at *
  have := x.isLt
  simp at *
  omega

/-- Evaluate both decoders on one case. `args` are the case's facts and the `Rel` lemmas. -/
syntax "dec_leaf" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| dec_leaf [$args,*]) => `(tactic| simp [encdec_backwards, Sail.BitVec.extractLsb,
      DecOK, estate_pure_bind, ite_app, regidx_beq, bne, LeanRV32IMC.Functions.zreg, zero_extend, Sail.BitVec.zeroExtend, encdec_reg_backwards_eq, encdec_reg_backwards_pure, encdec_reg_backwards_matches_eq, bind, EStateM.bind, pure, EStateM.pure,
      RV32_Arch_Model.ext_decode, Instr.toSail, word_eq_false, ex19_0_eq_false, ex14_0_eq_false, ex14_14, ex14_13, ex13_12,
      ex12_12, encdec_uop_backwards, encdec_uop_backwards_matches, uopToSail, encdec_bop_backwards,
      encdec_bop_backwards_matches, bopToSail, sopToSail, ropToSail, encdec_iop_backwards, encdec_iop_backwards_matches, iopToSail,
      encdec_csrop_backwards, encdec_csrop_backwards_matches, csropToSail, encdec_mul_op_backwards,
      encdec_mul_op_backwards_matches, mulopToSail, RV32_Arch_Model.encdec_mul_op_backwards, RV32_Arch_Model.encdec_csrop_backwards,
      width_enc_backwards, width_enc_backwards_matches, bool_bits_backwards, bool_bits_backwards_matches,
      LeanRV32IMC.Functions.xlen, LeanRV32IMC.Functions.not, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports,
      Sail.BitVec.access, RV32_Arch_Model.access, valid_load_encdec, LeanRV32IMC.Functions.xlen_bytes, ↓jal_imm, ↓btype_imm, $args,*]
    )

end LIFTRV32Sail.Sail_Bridge
