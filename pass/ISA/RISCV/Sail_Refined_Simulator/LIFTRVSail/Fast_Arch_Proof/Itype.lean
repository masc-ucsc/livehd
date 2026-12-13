/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: I-type, immediate shifts, LUI and AUIPC

The step lemmas of the I-type ALU instructions, the shifts by an immediate, LUI and AUIPC.
-/
import LIFTRVSail.Fast_Arch_Proof.Rtype
import LIFTRVSail.Fast_Arch_Proof.Imm
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

/-- `execute_ITYPE`'s value, on the sign-extended immediate. -/
def itypeVal (op : iop) (a b : BitVec 32) : BitVec 32 :=
  match op with
  | .ADDI => a + b
  | .SLTI => (bool_to_bits (decide (a.toInt < b.toInt))).zeroExtend 32
  | .SLTIU => (bool_to_bits (decide (a.toNat < b.toNat))).zeroExtend 32
  | .ANDI => a &&& b
  | .ORI => a ||| b
  | .XORI => a ^^^ b

theorem execute_ITYPE_eq (m : Machine) (imm : BitVec 12) (rs1 rd : regidx) (op : iop) :
    execute m (.ITYPE imm rs1 rd op) = (RETIRE_SUCCESS, wX_bits m rd (itypeVal op (rX_bits m rs1) (imm.signExtend 32))) := by
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_ITYPE itypeVal; cases op <;> rfl

theorem itype_addi (a b : UInt32) : itypeVal .ADDI a.toBitVec b.toBitVec = (a + b).toBitVec := rtype_add a b
theorem itype_andi (a b : UInt32) : itypeVal .ANDI a.toBitVec b.toBitVec = (a &&& b).toBitVec := rtype_and a b
theorem itype_ori (a b : UInt32) : itypeVal .ORI a.toBitVec b.toBitVec = (a ||| b).toBitVec := rtype_or a b
theorem itype_xori (a b : UInt32) : itypeVal .XORI a.toBitVec b.toBitVec = (a ^^^ b).toBitVec := rtype_xor a b
theorem itype_slti (a b : UInt32) :
    itypeVal .SLTI a.toBitVec b.toBitVec = (if slt32 a b then (1 : UInt32) else 0).toBitVec := rtype_slt a b
theorem itype_sltiu (a b : UInt32) :
    itypeVal .SLTIU a.toBitVec b.toBitVec = (if a < b then (1 : UInt32) else 0).toBitVec := rtype_sltu a b

/-- The step of an I-type ALU instruction on the fast path. -/
theorem itype_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : iop) (f : UInt32 → UInt32 → UInt32) (hf : ∀ a b, itypeVal op a.toBitVec b.toBitVec = (f a b).toBitVec)
    (hop : opOf (rd32 m.pages m.pc) = 0x13)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .ITYPE ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5)
        ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) op) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdOf (rd32 m.pages m.pc))
      (f (rget m.x (rs1Of (rd32 m.pages m.pc))) (immI (rd32 m.pages m.pc))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec _ _ (rdOf_lt _)
  rw [execute_ITYPE_eq, rX_bits_view _ m.x h.xsize h.x0 rfl _ (rs1Of_lt _), ← immI_eq, hf]

macro "dec_itype_tac" h1:term:max h2:term:max : tactic => `(tactic| (
  rw [← rs1_eq, ← rd_eq]; unfold ext_decode
  simp only [op_lit _ _ $h1, f3_lit _ _ $h2]; rfl))

/-! ## Shifts by an immediate -/

def shiftVal (op : sop) (a : BitVec 32) (s : BitVec 5) : BitVec 32 :=
  match op with
  | .SLLI => a <<< s
  | .SRLI => a >>> s
  | .SRAI => shift_bits_right_arith a s

theorem execute_SHIFTIOP_eq (m : Machine) (shamt : BitVec 6) (rs1 rd : regidx) (op : sop) :
    execute m (.SHIFTIOP shamt rs1 rd op) =
      (RETIRE_SUCCESS, wX_bits m rd (shiftVal op (rX_bits m rs1) (shamt.extractLsb 4 0))) := by
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_SHIFTIOP shiftVal; cases op <;> rfl

theorem shamt_toNat (w : UInt32) :
    ((w.toBitVec.extractLsb 25 20 : BitVec 6).extractLsb 4 0).toNat = (rs2Of w).toNat := by
  rw [BitVec.extractLsb_toNat, BitVec.extractLsb_toNat]
  unfold rs2Of
  rw [UInt32.toNat_and, UInt32.toNat_shiftRight]
  have : (31 : UInt32).toNat = 2 ^ 5 - 1 := rfl
  rw [this, Nat.and_two_pow_sub_one_eq_mod]
  have h20 : (20 : UInt32).toNat % 32 = 20 := rfl
  rw [h20, UInt32.toNat_toBitVec]
  simp only [Nat.shiftRight_eq_div_pow]
  omega

theorem shift_slli (a sh : UInt32) (w : UInt32) (hsh : sh = rs2Of w) :
    shiftVal .SLLI a.toBitVec ((w.toBitVec.extractLsb 25 20 : BitVec 6).extractLsb 4 0) = (a <<< sh).toBitVec := by
  simp only [shiftVal, UInt32.toBitVec_shiftLeft, BitVec.shiftLeft_eq', shamt_toNat, shamt32, hsh]
  have := rs2Of_lt w; rw [Nat.mod_eq_of_lt this]
theorem shift_srli (a sh : UInt32) (w : UInt32) (hsh : sh = rs2Of w) :
    shiftVal .SRLI a.toBitVec ((w.toBitVec.extractLsb 25 20 : BitVec 6).extractLsb 4 0) = (a >>> sh).toBitVec := by
  simp only [shiftVal, UInt32.toBitVec_shiftRight, BitVec.ushiftRight_eq', shamt_toNat, shamt32, hsh]
  have := rs2Of_lt w; rw [Nat.mod_eq_of_lt this]
theorem shift_srai (a sh : UInt32) (w : UInt32) (hsh : sh = rs2Of w) :
    shiftVal .SRAI a.toBitVec ((w.toBitVec.extractLsb 25 20 : BitVec 6).extractLsb 4 0) = (sra32 a sh).toBitVec := by
  simp only [shiftVal, shift_bits_right_arith, shamt_toNat]
  rw [shift_right_arith_eq _ _ (rs2Of_lt w), sra32_eq, hsh, Nat.mod_eq_of_lt (rs2Of_lt w)]

theorem shift_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : sop) (f : UInt32 → UInt32 → UInt32)
    (hf : ∀ a, shiftVal op a.toBitVec (((rd32 m.pages m.pc).toBitVec.extractLsb 25 20 : BitVec 6).extractLsb 4 0) =
      (f a (rs2Of (rd32 m.pages m.pc))).toBitVec)
    (hop : opOf (rd32 m.pages m.pc) = 0x13)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .SHIFTIOP ((rd32 m.pages m.pc).toBitVec.extractLsb 25 20) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5)
        ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) op) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdOf (rd32 m.pages m.pc))
      (f (rget m.x (rs1Of (rd32 m.pages m.pc))) (rs2Of (rd32 m.pages m.pc))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec _ _ (rdOf_lt _)
  rw [execute_SHIFTIOP_eq, rX_bits_view _ m.x h.xsize h.x0 rfl _ (rs1Of_lt _), hf]

theorem hi6_zero (w : UInt32) (h : f7Of w = 0) : w.toBitVec.extractLsb 31 26 = 0#6 := by
  apply BitVec.eq_of_toNat_eq; rw [hi6_of_f7, h]; rfl
theorem hi6_srai (w : UInt32) (h : f7Of w = 0x20) : w.toBitVec.extractLsb 31 26 = 0b010000#6 := by
  apply BitVec.eq_of_toNat_eq; rw [hi6_of_f7, h]; rfl
theorem b25_zero (w : UInt32) (h : f7Of w = 0) :
    Arch_Model.access (w.toBitVec.extractLsb 25 20 : BitVec (25 - 20 + 1)) 5 = 0#1 := by
  rw [bit25_of_f7, h]; rfl
theorem b25_srai (w : UInt32) (h : f7Of w = 0x20) :
    Arch_Model.access (w.toBitVec.extractLsb 25 20 : BitVec (25 - 20 + 1)) 5 = 0#1 := by
  rw [bit25_of_f7, h]; rfl

/-! ## LUI and AUIPC -/

theorem utype_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : uop) (c : UInt32) (hop : opOf (rd32 m.pages m.pc) = c) (hc : c &&& 3 = 3) (v : UInt32)
    (hv : (match op with
      | .LUI => ((rd32 m.pages m.pc).toBitVec.extractLsb 31 12 ++ 0x000#12).signExtend 32
      | .AUIPC => m.pc.toBitVec + ((rd32 m.pages m.pc).toBitVec.extractLsb 31 12 ++ 0x000#12).signExtend 32) =
      v.toBitVec)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .UTYPE ((rd32 m.pages m.pc).toBitVec.extractLsb 31 12) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) op) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdOf (rd32 m.pages m.pc)) v)
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hpc (low_of_op _ _ hop hc) _ hdec _ _ (rdOf_lt _)
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_UTYPE
  rw [← hv]
  cases op <;> rfl

end LIFTRVSail.Fast_Arch_Proof
