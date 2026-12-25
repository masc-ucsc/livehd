/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: R-type values

`execute_RTYPE`'s value (`rtypeVal`) on words equals `Fast_Engine`'s operation: add, sub, and, or, xor,
the shifts (Sail's arithmetic shift is `sshiftRight`), and the signed and unsigned comparisons.
-/
import LIFTRV32Sail.Fast_Arch_Proof.DecSpec
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine LIFTRV RV32_Arch_Model

/-- `execute_RTYPE`'s value. -/
def rtypeVal (op : rop) (a b : BitVec 32) : BitVec 32 :=
  match op with
  | .ADD => a + b
  | .SLT => (bool_to_bits (decide (a.toInt < b.toInt))).zeroExtend 32
  | .SLTU => (bool_to_bits (decide (a.toNat < b.toNat))).zeroExtend 32
  | .AND => a &&& b
  | .OR => a ||| b
  | .XOR => a ^^^ b
  | .SLL => a <<< (b.extractLsb 4 0)
  | .SRL => a >>> (b.extractLsb 4 0)
  | .SUB => a - b
  | .SRA => shift_bits_right_arith a (b.extractLsb 4 0)

theorem execute_RTYPE_eq (m : Machine) (rs2 rs1 rd : regidx) (op : rop) :
    execute m (.RTYPE rs2 rs1 rd op) = (RETIRE_SUCCESS, wX_bits m rd (rtypeVal op (rX_bits m rs1) (rX_bits m rs2))) := by
  simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_RTYPE rtypeVal; cases op <;> rfl

theorem bool_bits (c : Bool) : (bool_to_bits c).zeroExtend 32 = (if c then (1 : UInt32) else 0).toBitVec := by
  cases c <;> rfl

theorem shamt5 (b : UInt32) : (b.toBitVec.extractLsb 4 0).toNat = b.toNat % 32 := by
  rw [BitVec.extractLsb_toNat]; simp [UInt32.toNat_toBitVec]

theorem shamt32 (b : UInt32) : (b.toBitVec % 32).toNat = b.toNat % 32 := by
  rw [BitVec.toNat_umod]; rfl

/-- Sail's arithmetic shift is `sshiftRight` (for shifts below 32). -/
theorem shift_right_arith_eq (a : BitVec 32) (s : Nat) (_hs : s < 32) :
    shift_right_arith a s = a.sshiftRight s := by
  unfold shift_right_arith
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb, BitVec.getLsbD_signExtend,
    BitVec.getLsbD_sshiftRight, hi, decide_true, Bool.true_and]
  have : i < 32 - 1 + s - s + 1 := by omega
  simp only [this, decide_true, Bool.true_and, show s + i < 32 + s by omega, show ¬ (32 ≤ i) by omega,
    decide_false, Bool.not_false]
  all_goals (by_cases h2 : s + i < 32 <;> simp [h2, BitVec.msb_eq_getLsbD_last])

theorem rtype_sll (a b : UInt32) : rtypeVal .SLL a.toBitVec b.toBitVec = (a <<< b).toBitVec := by
  simp only [rtypeVal, UInt32.toBitVec_shiftLeft, BitVec.shiftLeft_eq', shamt5, shamt32]
theorem rtype_srl (a b : UInt32) : rtypeVal .SRL a.toBitVec b.toBitVec = (a >>> b).toBitVec := by
  simp only [rtypeVal, UInt32.toBitVec_shiftRight, BitVec.ushiftRight_eq', shamt5, shamt32]

theorem sra32_eq (a b : UInt32) : (sra32 a b).toBitVec = a.toBitVec.sshiftRight (b.toNat % 32) := by
  unfold sra32
  rw [Int32.toBitVec_toUInt32, Int32.toBitVec_shiftRight, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]
  unfold BitVec.sshiftRight'
  congr 1
  have h1 : (b &&& 31).toNat = b.toNat % 32 := by
    rw [UInt32.toNat_and]; have : (31 : UInt32).toNat = 2 ^ 5 - 1 := rfl; rw [this, Nat.and_two_pow_sub_one_eq_mod]
  have h2 : (b &&& 31).toBitVec.toNat < 32 := by rw [UInt32.toNat_toBitVec, h1]; omega
  have hm : (b &&& 31).toBitVec.msb = false := by
    rw [BitVec.msb_eq_decide]; simp only [decide_eq_false_iff_not, Nat.not_le]; omega
  have hm32 : (32#32 : BitVec 32).msb = false := by decide
  rw [BitVec.smod_eq]
  simp only [hm, show BitVec.msb (32 : BitVec 32) = false from hm32]
  show ((b &&& 31).toBitVec % 32).toNat = _
  rw [BitVec.toNat_umod, UInt32.toNat_toBitVec, h1]
  simp

theorem rtype_sra (a b : UInt32) : rtypeVal .SRA a.toBitVec b.toBitVec = (sra32 a b).toBitVec := by
  simp only [rtypeVal, shift_bits_right_arith, shamt5]
  rw [shift_right_arith_eq _ _ (by omega), sra32_eq]

theorem rtype_add (a b : UInt32) : rtypeVal .ADD a.toBitVec b.toBitVec = (a + b).toBitVec := by
  simp [rtypeVal, UInt32.toBitVec_add]
theorem rtype_sub (a b : UInt32) : rtypeVal .SUB a.toBitVec b.toBitVec = (a - b).toBitVec := by
  simp [rtypeVal, UInt32.toBitVec_sub]
theorem rtype_and (a b : UInt32) : rtypeVal .AND a.toBitVec b.toBitVec = (a &&& b).toBitVec := by
  simp [rtypeVal, UInt32.toBitVec_and]
theorem rtype_or (a b : UInt32) : rtypeVal .OR a.toBitVec b.toBitVec = (a ||| b).toBitVec := by
  simp [rtypeVal, UInt32.toBitVec_or]
theorem rtype_xor (a b : UInt32) : rtypeVal .XOR a.toBitVec b.toBitVec = (a ^^^ b).toBitVec := by
  simp [rtypeVal, UInt32.toBitVec_xor]
theorem rtype_sltu (a b : UInt32) :
    rtypeVal .SLTU a.toBitVec b.toBitVec = (if a < b then (1 : UInt32) else 0).toBitVec := by
  simp only [rtypeVal, bool_bits]
  congr 1
  simp [UInt32.lt_iff_toNat_lt]
theorem rtype_slt (a b : UInt32) :
    rtypeVal .SLT a.toBitVec b.toBitVec = (if slt32 a b then (1 : UInt32) else 0).toBitVec := by
  simp only [rtypeVal, bool_bits, slt32]
  congr 1

end LIFTRV32Sail.Fast_Arch_Proof
