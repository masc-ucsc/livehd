/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the decoder's building blocks

Sail's RV64 decoder (`encdec_backwards`, which `ext_decode` calls) tries its patterns in a row: each attempt reads the
word's fields, compares some with constants, and returns `some instruction` or `none`; the last two are `FENCE.I` and
`ILLEGAL`. `RV64_Arch_Model`'s decoder (`RV64_Arch_Model.ext_decode`, `RV64_Arch_Model/Decode.lean`) is one `match` on the opcode,
then on the funct fields. The decoder theorem (`Decode.lean`) splits on the opcode, then on the fields the patterns
of that opcode compare, until every comparison of both decoders is decided; `dec64_leaf` then evaluates both
decoders on that case. This is route 1's RV32 proof (`LIFTRV32Sail/Sail_Bridge/DecodeBase.lean`) at RV64.

**What the decoders read of the state** (`DecRegs`). Sail's decoder reads the state only through `currentlyEnabled`
(and `virtual_memory_supported`, which calls it): `Ext_Zicfilp` on every word (the first attempt, `LPAD`), and
`Ext_M`, `Ext_Zmmul`, `Ext_Zaamo`, `Ext_Zalrsc`, `Ext_Zacas`, `Ext_Zabha`, `Ext_Sv32`..`Ext_Sv57` (SFENCE.VMA's,
through `virtual_memory_supported`: Sv39 follows `misa.S`), `Ext_Zicsr`, `Ext_Zifencei` on the words of their
patterns; the compressed decoder reads `Ext_Zca`. All but `Ext_Zicfilp` read only `misa` (or nothing):
`DecRegs.misa`. `Ext_Zicfilp` reads the privilege and, by privilege, `mseccfg`, `menvcfg` or
`senvcfg` (Sail's `get_xLPE`): `DecRegs.zicfilp` states its value. Each `currentlyEnabled` lemma below is proved from
these two fields alone.

This module holds what `dec64_leaf` needs:
- `DecRegs`, and `currentlyEnabled` under it, extension by extension;
- the helpers Sail's attempts call, in closed form (`encdec_reg_backwards` never fails: the E base is off);
- Sail's comparisons of fields that span several of `RV64_Arch_Model`'s fields (the whole word, bits 19..0 and 14..0)
  refuted when the opcode differs, and split into fields when it does not;
- the sub-fields Sail reads as sub-fields of funct3 and funct7;
- the immediates Sail assembles right to left and `RV64_Arch_Model` left to right (JAL, the branches);
- the case splits: the 32 opcodes whose low bits are 0b11, the values of a 1-, 2- and 3-bit field.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Iface
import LIFTRV64Sail.RV64_Arch_Model.Decode

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-! ## What the decoders read -/

/-- **The registers Sail's decoders read**, with `RV64_Arch_Model`'s values. The first field is `misa`: every extension
the decoders ask about, other than Zicfilp, follows `misa` or is fixed. The second is Zicfilp's `currentlyEnabled`,
which reads the privilege and that privilege's landing-pad enable (`mseccfg`, `menvcfg` or `senvcfg`). -/
structure DecRegs (m : RV64_Arch_Model.Machine) (s : St) : Prop where
  misa : (PreSail.readReg Register.misa : SailM (BitVec 64)) s = .ok m.csr.misa s
  zicfilp : currentlyEnabled .Ext_Zicfilp s = .ok (RV64_Arch_Model.currentlyEnabled m .Ext_Zicfilp) s

/-- `DecRegs` from register reads: `misa` and the privilege with `RV64_Arch_Model`'s values, and the three landing-pad
enable registers present (any value: Zicfilp is off). -/
theorem DecRegs.of_regs {m : RV64_Arch_Model.Machine} {s : St}
    (hmisa : (PreSail.readReg Register.misa : SailM (BitVec 64)) s = .ok m.csr.misa s)
    (hpriv : (PreSail.readReg Register.cur_privilege : SailM Privilege) s = .ok (privToSail m.priv) s)
    (hmsec : ∃ v, (PreSail.readReg Register.mseccfg : SailM (BitVec 64)) s = .ok v s)
    (hmenv : ∃ v, (PreSail.readReg Register.menvcfg : SailM (BitVec 64)) s = .ok v s)
    (hsenv : ∃ v, (PreSail.readReg Register.senvcfg : SailM (BitVec 64)) s = .ok v s) : DecRegs m s where
  misa := hmisa
  zicfilp := by
    obtain ⟨v1, h1⟩ := hmsec
    obtain ⟨v2, h2⟩ := hmenv
    obtain ⟨v3, h3⟩ := hsenv
    cases hp : m.priv <;> simp only [hp, privToSail] at hpriv <;>
      by_cases hS : _get_Misa_S m.csr.misa = 1#1 <;>
      simp [currentlyEnabled, get_xLPE, hartSupports, hpriv, h1, h2, h3, hmisa, bind, EStateM.bind, pure,
        EStateM.pure, LeanRV64IMAC.Functions.not, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, hS,
        Sail.readReg]

namespace Dec

/-- The unfolding `simp` uses for one `currentlyEnabled` call under `DecRegs`. -/
macro "ce64_simp" h:term : tactic => `(tactic|
  simp [currentlyEnabled, hartSupports, LeanRV64IMAC.Functions.xlen, LeanRV64IMAC.Functions.not, ($h).misa,
    RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, bind, EStateM.bind, pure, EStateM.pure,
    _get_Misa_A, RV64_Arch_Model._get_Misa_A, _get_Misa_C, RV64_Arch_Model._get_Misa_C, _get_Misa_M, RV64_Arch_Model._get_Misa_M,
    _get_Misa_S, RV64_Arch_Model._get_Misa_S, Sail.BitVec.extractLsb])

variable {m : RV64_Arch_Model.Machine} {s : St}

theorem cE_Zicfilp (h : DecRegs m s) : currentlyEnabled .Ext_Zicfilp s = .ok false s := by
  rw [h.zicfilp]; simp [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports]

theorem cE_Zicsr (s : St) : currentlyEnabled .Ext_Zicsr s = .ok true s := by
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure]
theorem cE_Zifencei (s : St) : currentlyEnabled .Ext_Zifencei s = .ok true s := by
  simp [currentlyEnabled, hartSupports, pure, EStateM.pure]

theorem cE_M (h : DecRegs m s) :
    currentlyEnabled .Ext_M s = .ok (RV64_Arch_Model.currentlyEnabled m .Ext_M) s := by ce64_simp h
theorem cE_Zmmul (h : DecRegs m s) :
    currentlyEnabled .Ext_Zmmul s = .ok (RV64_Arch_Model.currentlyEnabled m .Ext_Zmmul) s := by ce64_simp h
theorem cE_Zaamo (h : DecRegs m s) :
    currentlyEnabled .Ext_Zaamo s = .ok (RV64_Arch_Model.currentlyEnabled m .Ext_Zaamo) s := by ce64_simp h
theorem cE_Zalrsc (h : DecRegs m s) :
    currentlyEnabled .Ext_Zalrsc s = .ok (RV64_Arch_Model.currentlyEnabled m .Ext_Zalrsc) s := by ce64_simp h
theorem cE_Zabha (h : DecRegs m s) : currentlyEnabled .Ext_Zabha s = .ok false s := by ce64_simp h
theorem cE_Zacas (h : DecRegs m s) : currentlyEnabled .Ext_Zacas s = .ok false s := by ce64_simp h
theorem cE_Zca (h : DecRegs m s) :
    currentlyEnabled .Ext_Zca s = .ok (RV64_Arch_Model.currentlyEnabled m .Ext_Zca) s := by ce64_simp h

/-- Sail's `virtual_memory_supported`: Sv39 is supported, and enabled when `misa.S` is set. -/
theorem virtual_memory_supported_eq (h : DecRegs m s) :
    LeanRV64IMAC.Functions.virtual_memory_supported () s = .ok (RV64_Arch_Model.virtual_memory_supported m) s := by
  simp [LeanRV64IMAC.Functions.virtual_memory_supported, currentlyEnabled, hartSupports,
    LeanRV64IMAC.Functions.xlen, h.misa, bind, EStateM.bind, pure, EStateM.pure, RV64_Arch_Model.virtual_memory_supported,
    RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, _get_Misa_S, RV64_Arch_Model._get_Misa_S, Sail.BitVec.extractLsb]

/-! ## Sail's helpers, closed -/

theorem extractLsb_full5 (r : BitVec 5) : r.extractLsb 4 0 = r := by
  apply BitVec.eq_of_toNat_eq
  simp [BitVec.extractLsb, BitVec.extractLsb']

theorem encdec_reg_backwards_eq (r : BitVec 5) (s : St) :
    encdec_reg_backwards r s = EStateM.Result.ok (regidx.Regidx r) s := by
  simp [encdec_reg_backwards, LeanRV64IMAC.Functions.base_E_enabled, LeanRV64IMAC.Functions.not,
    Sail.BitVec.extractLsb, pure, EStateM.pure, LeanRV64IMAC.Functions.regidx_bit_width, extractLsb_full5]

/-- The same as an action: `pure`. -/
theorem encdec_reg_backwards_pure (r : BitVec 5) :
    (encdec_reg_backwards r : SailM regidx) = pure (regidx.Regidx r) := by
  funext s; exact encdec_reg_backwards_eq r s

/-- Sail's derived `==` on register indices compares the indices. -/
theorem regidx_beq (a b : BitVec 5) : (regidx.Regidx a == regidx.Regidx b) = (a == b) := rfl

theorem encdec_reg_backwards_matches_eq (r : BitVec 5) : encdec_reg_backwards_matches r = true := by
  simp [encdec_reg_backwards_matches, LeanRV64IMAC.Functions.base_E_enabled, LeanRV64IMAC.Functions.not]

/-- Sail's `bool_bits` on a symbolic bit (an AMO's `aq` and `rl`). -/
theorem bool_bits_backwards_eq (b : BitVec 1) : bool_bits_backwards b = (b == 1#1) := by
  revert b; decide

theorem bool_bits_backwards_matches_eq (b : BitVec 1) : bool_bits_backwards_matches b = true := by
  revert b; decide

/-- Sail's derived `==` on AMO operations, as numbers. -/
def amoNat : amoop → Nat
  | .AMOSWAP => 0 | .AMOADD => 1 | .AMOXOR => 2 | .AMOAND => 3 | .AMOOR => 4 | .AMOMIN => 5 | .AMOMAX => 6
  | .AMOMINU => 7 | .AMOMAXU => 8 | .AMOCAS => 9

theorem amoop_beq (p q : amoop) : (p == q) = (amoNat p == amoNat q) := by
  cases p <;> cases q <;> rfl

/-- `pure` then `bind`, for actions not yet applied to a state. -/
theorem estate_pure_bind {ε σ α β : Type} (x : α) (f : α → EStateM ε σ β) : (EStateM.pure x).bind f = f x := rfl

/-- An `if` between two actions, applied to a state. -/
theorem ite_app {ε σ α : Type} (c : Prop) [Decidable c] (f g : EStateM ε σ α) (x : σ) :
    (if c then f else g) x = if c then f x else g x := by
  split <;> rfl

/-! ## Fields that span several of `RV64_Arch_Model`'s fields -/

/-- `toNat` and `omega`, for statements about fields of a word. -/
macro "bv_fields64" : tactic => `(tactic| (
  simp only [BitVec.toNat_eq, BitVec.extractLsb_toNat, Nat.shiftRight_eq_div_pow, ne_eq] at *
  omega))

theorem word_eq_false (w c : BitVec 32) (h : w.extractLsb 6 0 ≠ c.extractLsb 6 0) : (w = c) = False := by
  simp only [eq_iff_iff, iff_false]; intro he; subst he; exact h rfl

theorem ex19_0_eq_false (w : BitVec 32) (c : BitVec 20) (h : w.extractLsb 6 0 ≠ c.extractLsb 6 0) :
    (w.extractLsb 19 0 = c) = False := by
  simp only [eq_iff_iff, iff_false]; intro he; apply h; subst he; bv_fields64

theorem ex14_0_eq_false (w : BitVec 32) (c : BitVec 15) (h : w.extractLsb 6 0 ≠ c.extractLsb 6 0) :
    (w.extractLsb 14 0 = c) = False := by
  simp only [eq_iff_iff, iff_false]; intro he; apply h; subst he; bv_fields64

theorem ex11_0_eq_false (w : BitVec 32) (c : BitVec 12) (h : w.extractLsb 6 0 ≠ c.extractLsb 6 0) :
    (w.extractLsb 11 0 = c) = False := by
  simp only [eq_iff_iff, iff_false]; intro he; apply h; subst he; bv_fields64

theorem ex19_0_iff (w : BitVec 32) (c : BitVec 20) :
    (w.extractLsb 19 0 = c) ↔ (w.extractLsb 19 15 = c.extractLsb 19 15 ∧ w.extractLsb 14 12 = c.extractLsb 14 12 ∧
      w.extractLsb 11 7 = c.extractLsb 11 7 ∧ w.extractLsb 6 0 = c.extractLsb 6 0) := by
  bv_fields64

theorem ex14_0_iff (w : BitVec 32) (c : BitVec 15) :
    (w.extractLsb 14 0 = c) ↔ (w.extractLsb 14 12 = c.extractLsb 14 12 ∧ w.extractLsb 11 7 = c.extractLsb 11 7 ∧
      w.extractLsb 6 0 = c.extractLsb 6 0) := by
  bv_fields64

theorem word_iff' (w c : BitVec 32) :
    (w = c) ↔ (w.extractLsb 31 20 = c.extractLsb 31 20 ∧ w.extractLsb 19 15 = c.extractLsb 19 15 ∧
      w.extractLsb 14 12 = c.extractLsb 14 12 ∧ w.extractLsb 11 7 = c.extractLsb 11 7 ∧
      w.extractLsb 6 0 = c.extractLsb 6 0) := by
  bv_fields64

/-! ## Sub-fields -/

theorem ex14_14 (w : BitVec 32) : w.extractLsb 14 14 = (w.extractLsb 14 12).extractLsb 2 2 := by bv_fields64
theorem ex14_13 (w : BitVec 32) : w.extractLsb 14 13 = (w.extractLsb 14 12).extractLsb 2 1 := by bv_fields64
theorem ex13_12 (w : BitVec 32) : w.extractLsb 13 12 = (w.extractLsb 14 12).extractLsb 1 0 := by bv_fields64
theorem ex12_12 (w : BitVec 32) : w.extractLsb 12 12 = (w.extractLsb 14 12).extractLsb 0 0 := by bv_fields64

/-! ## Immediates Sail assembles right to left -/

theorem toNat_append' {n k : Nat} (x : BitVec n) (y : BitVec k) : (x ++ y).toNat = x.toNat * 2 ^ k + y.toNat := by
  rw [BitVec.toNat_append, ← Nat.shiftLeft_add_eq_or_of_lt y.isLt, Nat.shiftLeft_eq]

/-- JAL's offset: Sail's form (as the generated decoder writes it) is `RV64_Arch_Model`'s. -/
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

theorem bv1_cases (f : BitVec 1) : f = 0#1 ∨ f = 1#1 := by
  revert f; decide

theorem bv2_cases (f : BitVec 2) : f = 0#2 ∨ f = 1#2 ∨ f = 2#2 ∨ f = 3#2 := by
  revert f; decide

theorem bv3_cases (f : BitVec 3) :
    f = 0#3 ∨ f = 1#3 ∨ f = 2#3 ∨ f = 3#3 ∨ f = 4#3 ∨ f = 5#3 ∨ f = 6#3 ∨ f = 7#3 := by
  revert f; decide

theorem bv5_cases (f : BitVec 5) :
    f = 0#5 ∨ f = 1#5 ∨ f = 2#5 ∨ f = 3#5 ∨ f = 4#5 ∨ f = 5#5 ∨ f = 6#5 ∨ f = 7#5 ∨
    f = 8#5 ∨ f = 9#5 ∨ f = 10#5 ∨ f = 11#5 ∨ f = 12#5 ∨ f = 13#5 ∨ f = 14#5 ∨ f = 15#5 ∨
    f = 16#5 ∨ f = 17#5 ∨ f = 18#5 ∨ f = 19#5 ∨ f = 20#5 ∨ f = 21#5 ∨ f = 22#5 ∨ f = 23#5 ∨
    f = 24#5 ∨ f = 25#5 ∨ f = 26#5 ∨ f = 27#5 ∨ f = 28#5 ∨ f = 29#5 ∨ f = 30#5 ∨ f = 31#5 := by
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

end Dec

/-- The decoder theorem's statement for one word: Sail's decoder returns the image of `RV64_Arch_Model`'s, and keeps the
state. -/
def DecOK (m : RV64_Arch_Model.Machine) (s : St) (w : BitVec 32) : Prop :=
  encdec_backwards w s = EStateM.Result.ok (Instr.toSail (RV64_Arch_Model.ext_decode m w)) s

namespace Dec

/-- Evaluate both decoders on one case. `args` are the case's facts and the `DecRegs` lemmas. -/
syntax "dec64_leaf" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| dec64_leaf [$args,*]) => `(tactic| simp [encdec_backwards, Sail.BitVec.extractLsb,
      DecOK, estate_pure_bind, ite_app, regidx_beq, bne, LeanRV64IMAC.Functions.zreg, zero_extend,
      Sail.BitVec.zeroExtend, encdec_reg_backwards_eq, encdec_reg_backwards_pure, encdec_reg_backwards_matches_eq,
      bind, EStateM.bind, pure, EStateM.pure,
      RV64_Arch_Model.ext_decode, Instr.toSail, word_eq_false, ex19_0_eq_false, ex14_0_eq_false, ex11_0_eq_false,
      ex14_14, ex14_13, ex13_12, ex12_12, encdec_uop_backwards, encdec_uop_backwards_matches, uopToSail,
      encdec_bop_backwards, encdec_bop_backwards_matches, bopToSail, sopToSail, ropToSail, ropwToSail, sopwToSail,
      encdec_iop_backwards, encdec_iop_backwards_matches, iopToSail,
      encdec_csrop_backwards, encdec_csrop_backwards_matches, csropToSail, encdec_mul_op_backwards,
      encdec_mul_op_backwards_matches, mulopToSail, RV64_Arch_Model.encdec_mul_op_backwards,
      RV64_Arch_Model.encdec_csrop_backwards, encdec_amoop_backwards, encdec_amoop_backwards_matches, amoopToSail,
      width_enc_backwards, width_enc_backwards_matches, width_enc_wide_backwards, width_enc_wide_backwards_matches,
      bool_bits_backwards_eq, bool_bits_backwards_matches_eq, amoop_beq, amoNat, amo_encoding_valid, lrsc_width_valid,
      LeanRV64IMAC.Functions.xlen, LeanRV64IMAC.Functions.xlen_bytes, LeanRV64IMAC.Functions.not,
      RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports,
      Sail.BitVec.access, valid_load_encdec, ↓jal_imm, ↓btype_imm, $args,*]
    )

end Dec

end LIFTRV64Sail.Sail_Bridge
