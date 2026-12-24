/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), the bridge: what the reading of Sail's RV64 `execute` needs

The reading of a monadic second model (`pass/ISA/Shared/LIFT/ISemRead.lean`, G5a) reads Sail's own `execute_*`
into `ISem` terms. Route 1's RV32 configuration (`LIFTRV32Sail/Sail_Bridge/ISemSailReadCfg.lean`) reads with
`RV32_Arch_Model`'s machine as the reference (its expressions read `RV32_Arch_Model`, under `Rel`). This RV64 configuration
(`sailRead64`) reads with Sail's own state as the reference: the expressions read Sail's state through
`sailIface64` (`Iface.lean`), the effects are `sailIface64`'s writes, and the run is `sailRun64`. The terms are
syntax: `RV64_Arch_Model`'s `execute` runs the same terms on its own machine (`RV64_Arch_Model/Exec.lean`).

What it gives the reading:
- Sail's RV64 instruction bodies and helpers to unfold, and Sail's spellings turned into `ISem`'s operators
  (this module's lemmas and `LIFT/ISemOps.lean`'s): unsigned and signed compares, `bool_to_bits`, Sail's
  arithmetic shift right, `to_bits_truncate`, the products and quotients (RV64's 64-bit and 32-bit forms), the
  alignment test on `Int`;
- Sail's monad by rewriting (`sail_bind_apply`), Sail's actions through `SailPrim`'s fields and the equations for
  every state (`Prim.lean`);
- the privilege `sailPriv` (a `match` on Sail's privilege is split on the routes' three privileges), the CSR check
  `sailCheck`, Sail's CSR read and write, MRET's trap return and the CSR callbacks (read as `rdcsr`, a CSR write,
  `xret` and nothing); SRET's trap return and SFENCE.VMA's flush through `SailPrim`'s fields (read as writes to
  their effect numbers, `ISemIface.lean`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Prim
import LIFT.ISemOps

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (isemSig64 resValidCsr resAddrCsr xlatRCsr xlatRWCsr resChkCsr sretCsr sfenceCsr toResult
  trapPriv)

/-! ## The side condition -/

/-- **The reading's side condition** on an instruction of `RV64_Arch_Model` from Sail's state `s`: an even jump or branch
target (Sail's `jump_to` asserts it); a load's or store's translation that is `XlatOK` and a physical read or write at
its result that does not fail in Sail's monad and faults only with its access fault (`XlatNT`, `XlatWNT`); an AMO's
translation that succeeds into RAM outside the MMIO windows (`AmoOK`). Nothing for the other instructions. -/
def ReadSide (s : St) : RV64_Arch_Model.Instr → Prop
  | .JAL imm _ => (sailPc s + imm.signExtend 64).getLsbD 0 = false
  | .BTYPE imm _ _ _ => (sailPc s + imm.signExtend 64).getLsbD 0 = false
  | .C_J imm => (sailPc s + ((imm ++ 0#1).signExtend 21).signExtend 64).getLsbD 0 = false
  | .C_BEQZ imm _ => (sailPc s + ((imm ++ 0#1).signExtend 13).signExtend 64).getLsbD 0 = false
  | .C_BNEZ imm _ => (sailPc s + ((imm ++ 0#1).signExtend 13).signExtend 64).getLsbD 0 = false
  | .LOAD imm rs1 _ _ w => XlatNT s (sailRdReg s rs1 + imm.signExtend 64) w
  | .STORE imm _ rs1 w => XlatWNT s (sailRdReg s rs1 + imm.signExtend 64) w
  | .LOADRES _ _ rs1 w _ => XlatNT s (sailRdReg s rs1) w
  | .STORECON _ _ _ rs1 w _ => XlatWNT s (sailRdReg s rs1) w
  | .AMO _ _ _ _ rs1 w _ => AmoOK s (sailRdReg s rs1) w
  | .C_LW uimm rsc _ => XlatNT s (sailRdReg s ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_LD uimm rsc _ => XlatNT s (sailRdReg s ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_SW uimm rsc1 _ => XlatWNT s (sailRdReg s ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_SD uimm rsc1 _ => XlatWNT s (sailRdReg s ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_LWSP uimm _ => XlatNT s (sailRdReg s 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_LDSP uimm _ => XlatNT s (sailRdReg s 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_SWSP uimm _ => XlatWNT s (sailRdReg s 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_SDSP uimm _ => XlatWNT s (sailRdReg s 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | _ => True

/-! ## Sail's spellings -/

theorem bool_to_bits_ofBool (b : Bool) : LeanRV64IMAC.Functions.bool_to_bits b = BitVec.ofBool b := by
  cases b <;> rfl

theorem bool_bits_forwards_ofBool (b : Bool) : bool_bits_forwards b = BitVec.ofBool b := by
  cases b <;> rfl

theorem zopz0zI_u_eq {n : Nat} (x y : BitVec n) : zopz0zI_u x y = decide (x.toNat < y.toNat) := by
  simp [zopz0zI_u, Sail.BitVec.toNatInt]

theorem zopz0zKzJ_u_eq {n : Nat} (x y : BitVec n) : zopz0zKzJ_u x y = decide (x.toNat ≥ y.toNat) := by
  simp [zopz0zKzJ_u, Sail.BitVec.toNatInt]

theorem zopz0zK_u_eq {n : Nat} (x y : BitVec n) : zopz0zK_u x y = decide (y.toNat < x.toNat) := by
  simp [zopz0zK_u, Sail.BitVec.toNatInt]

theorem zopz0zI_s_eq {n : Nat} (x y : BitVec n) : zopz0zI_s x y = decide (x.toInt < y.toInt) := by
  simp [zopz0zI_s]

theorem zopz0zK_s_eq {n : Nat} (x y : BitVec n) : zopz0zK_s x y = decide (y.toInt < x.toInt) := by
  simp [zopz0zK_s]

theorem zopz0zKzJ_s_eq {n : Nat} (x y : BitVec n) : zopz0zKzJ_s x y = decide (x.toInt ≥ y.toInt) := by
  simp [zopz0zKzJ_s]

/-- Sail's `to_bits_truncate`: the low `l` bits of an integer (`BitVec.ofInt`). -/
theorem to_bits_truncate_ofInt (l : Nat) (n : Int) :
    (LeanRV64IMAC.Functions.to_bits_truncate (l := l) n : BitVec l) = BitVec.ofInt l n := by
  apply BitVec.eq_of_toNat_eq
  simp only [LeanRV64IMAC.Functions.to_bits_truncate, Sail.get_slice_int,
    BitVec.extractLsb'_toNat, BitVec.toNat_ofInt, Nat.shiftRight_zero]
  have hpos : ∀ k : Nat, (0 : Int) < ((2 ^ k : Nat) : Int) := fun k => by
    have := Nat.two_pow_pos k; omega
  rw [show 0 + l + 1 = l + 1 by omega]
  have hm : 0 ≤ n % ((2 ^ (l + 1) : Nat) : Int) := Int.emod_nonneg _ (by have := hpos (l + 1); omega)
  have h2 := Int.toNat_emod hm (by have := hpos l; omega : (0 : Int) ≤ ((2 ^ l : Nat) : Int))
  rw [Int.toNat_natCast] at h2
  rw [← h2, Int.emod_emod_of_dvd]
  exact ⟨2, by rw [Nat.pow_succ, Int.natCast_mul]; rfl⟩

/-- Sail's arithmetic shift right (its prelude's `shift_right_arith`) at 64 bits is `sshiftRight`. -/
theorem sail_shift_right_arith64 (x : BitVec 64) (k : Nat) :
    LeanRV64IMAC.Functions.shift_right_arith x k = x.sshiftRight k := by
  have h1 : (((64 : Nat) : Int) + (k : Int)).toNat = 64 + k := by omega
  have h2 : (((64 : Nat) : Int) - 1 + (k : Int)).toNat = 64 - 1 + k := by omega
  simp only [LeanRV64IMAC.Functions.shift_right_arith, Sail.BitVec.length, sign_extend, Sail.BitVec.signExtend,
    Sail.BitVec.extractLsb, h1, h2]
  exact LIFT.ISem.sail_shift_right_arith x k

theorem sail_shift_bits_right_arith64 {m : Nat} (x : BitVec 64) (sh : BitVec m) :
    LeanRV64IMAC.Functions.shift_bits_right_arith x sh = x.sshiftRight sh.toNat := by
  simp only [LeanRV64IMAC.Functions.shift_bits_right_arith, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast,
    Int.toNat_natCast]
  exact sail_shift_right_arith64 x sh.toNat

/-- Sail's arithmetic shift right (its prelude's `shift_right_arith`) at 32 bits is `sshiftRight`. -/
theorem sail_shift_right_arith32 (x : BitVec 32) (k : Nat) :
    LeanRV64IMAC.Functions.shift_right_arith x k = x.sshiftRight k := by
  have h1 : (((32 : Nat) : Int) + (k : Int)).toNat = 32 + k := by omega
  have h2 : (((32 : Nat) : Int) - 1 + (k : Int)).toNat = 32 - 1 + k := by omega
  simp only [LeanRV64IMAC.Functions.shift_right_arith, Sail.BitVec.length, sign_extend, Sail.BitVec.signExtend,
    Sail.BitVec.extractLsb, h1, h2]
  exact LIFT.ISem.sail_shift_right_arith x k

theorem sail_shift_bits_right_arith32 {m : Nat} (x : BitVec 32) (sh : BitVec m) :
    LeanRV64IMAC.Functions.shift_bits_right_arith x sh = x.sshiftRight sh.toNat := by
  simp only [LeanRV64IMAC.Functions.shift_bits_right_arith, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast,
    Int.toNat_natCast]
  exact sail_shift_right_arith32 x sh.toNat

/-- Sail's alignment test on integers (`is_aligned_vaddr`): the address modulo the width is zero, as a bit-vector
`urem` (the width below `2 ^ 64`). -/
theorem sail_tmod_beq_zero (a : BitVec 64) (w : Nat) (hw : w < 2 ^ 64) :
    (Int.tmod (a.toNat : Int) (w : Int) == 0) = (a % BitVec.ofNat 64 w == 0#64) := by
  rw [← LIFT.ISem.toNat_mod_beq_zero a w hw]
  have : Int.tmod (a.toNat : Int) (w : Int) = ((a.toNat % w : Nat) : Int) := (Int.ofNat_tmod _ _).symm
  rw [this]
  cases h : (a.toNat % w) <;> simp <;> omega

theorem is_aligned_vaddr_eq (a : BitVec 64) (w : Nat) (hw : w < 2 ^ 64) :
    is_aligned_vaddr (.Virtaddr a) w = (a % BitVec.ofNat 64 w == 0#64) := by
  simp only [is_aligned_vaddr, Sail.BitVec.toNatInt]
  exact sail_tmod_beq_zero a w hw

/-- Sail's unsigned division by zero is all ones, else `udiv` (every width). -/
theorem sail_divu {w : Nat} (a b : BitVec w) :
    BitVec.ofInt w (if ((b.toNat : Int) == 0) = true then -1 else Int.tdiv (a.toNat : Int) (b.toNat : Int)) =
      if (b == 0#w) = true then BitVec.allOnes w else a / b := by
  by_cases hb : b = 0#w
  · subst hb
    simp only [BitVec.toNat_ofNat, Nat.zero_mod, Int.natCast_zero, beq_self_eq_true, ite_true]
    exact LIFT.ISem.ofInt_neg_one w
  · have h1 : ((b.toNat : Int) == 0) = false := by
      simp only [beq_eq_false_iff_ne, ne_eq]; intro h; apply hb; apply BitVec.eq_of_toNat_eq; simp; omega
    have h2 : (b == 0#w) = false := by simpa using hb
    simp only [h1, h2, Bool.false_eq_true, ite_false]
    rw [← Int.ofNat_tdiv, BitVec.ofInt_natCast]
    apply BitVec.eq_of_toNat_eq; simp only [BitVec.toNat_ofNat, BitVec.toNat_udiv]
    exact Nat.mod_eq_of_lt (Nat.lt_of_le_of_lt (Nat.div_le_self _ _) a.isLt)

theorem sail_remu {w : Nat} (a b : BitVec w) :
    BitVec.ofInt w (if ((b.toNat : Int) == 0) = true then (a.toNat : Int) else Int.tmod (a.toNat : Int) (b.toNat : Int)) =
      a % b := by
  have : (if ((b.toNat : Int) == 0) = true then (a.toNat : Int) else Int.tmod (a.toNat : Int) (b.toNat : Int)) =
      Int.tmod (a.toNat : Int) (b.toNat : Int) := by
    split
    · rename_i h; simp only [beq_iff_eq] at h; rw [h, Int.tmod_zero]
    · rfl
  rw [this, ← Int.ofNat_tmod, BitVec.ofInt_natCast]
  apply BitVec.eq_of_toNat_eq; simp only [BitVec.toNat_ofNat, BitVec.toNat_umod]
  exact Nat.mod_eq_of_lt (Nat.lt_of_le_of_lt (Nat.mod_le _ _) a.isLt)

theorem sail_rem {w : Nat} (a b : BitVec w) :
    BitVec.ofInt w (if (b.toInt == 0) = true then a.toInt else a.toInt.tmod b.toInt) = a.srem b := by
  have : (if (b.toInt == 0) = true then a.toInt else a.toInt.tmod b.toInt) = a.toInt.tmod b.toInt := by
    split
    · rename_i h; simp only [beq_iff_eq] at h; rw [h, Int.tmod_zero]
    · rfl
  rw [this, ← BitVec.toInt_srem, BitVec.ofInt_toInt]

/-- Sail's signed division on RV64 (DIV): by zero all ones; the overflow `-2^63 / -1` clamped to `-2^63` (the
quotient `2^63`); otherwise `sdiv`. Route 1's RV32 `sail_div32` at 64 bits. -/
theorem sail_div64 (a b : BitVec 64) :
    BitVec.ofInt 64 (if decide ((if (b.toInt == 0) = true then -1 else a.toInt.tdiv b.toInt) ≥ 9223372036854775808) = true
      then -9223372036854775808 else if (b.toInt == 0) = true then -1 else a.toInt.tdiv b.toInt) =
      if (b == 0#64) = true then BitVec.allOnes 64 else a.sdiv b := by
  by_cases hb : b = 0#64
  · subst hb
    have h0 : (0#64 : BitVec 64).toInt = 0 := rfl
    simp only [h0, beq_self_eq_true, ite_true]
    decide
  · have h1 : (b.toInt == 0) = false := by
      simp only [beq_eq_false_iff_ne, ne_eq]; intro h; apply hb; apply BitVec.eq_of_toInt_eq; rw [h]; rfl
    have h2 : (b == 0#64) = false := by simpa using hb
    simp only [h1, h2, Bool.false_eq_true, ite_false]
    apply BitVec.eq_of_toInt_eq
    rw [BitVec.toInt_sdiv]
    have hab := Int.natAbs_tdiv_le_natAbs a.toInt b.toInt
    have h3 := BitVec.le_toInt a
    have h4 := @BitVec.toInt_lt 64 a
    split
    · rename_i hge
      have hge' : a.toInt.tdiv b.toInt ≥ 9223372036854775808 := of_decide_eq_true hge
      have : a.toInt.tdiv b.toInt = 9223372036854775808 := by simp at h3 h4; omega
      rw [this]; decide
    · rename_i hlt
      rw [BitVec.toInt_ofInt]

/-- Sail's signed division on the low 32 bits (RV64's DIVW): route 1's RV32 `sail_div32`. -/
theorem sail_div32 (a b : BitVec 32) :
    BitVec.ofInt 32 (if decide ((if (b.toInt == 0) = true then -1 else a.toInt.tdiv b.toInt) ≥ 2147483648) = true
      then -2147483648 else if (b.toInt == 0) = true then -1 else a.toInt.tdiv b.toInt) =
      if (b == 0#32) = true then BitVec.allOnes 32 else a.sdiv b := by
  by_cases hb : b = 0#32
  · subst hb
    have h0 : (0#32 : BitVec 32).toInt = 0 := rfl
    simp only [h0, beq_self_eq_true, ite_true]
    decide
  · have h1 : (b.toInt == 0) = false := by
      simp only [beq_eq_false_iff_ne, ne_eq]; intro h; apply hb; apply BitVec.eq_of_toInt_eq; rw [h]; rfl
    have h2 : (b == 0#32) = false := by simpa using hb
    simp only [h1, h2, Bool.false_eq_true, ite_false]
    apply BitVec.eq_of_toInt_eq
    rw [BitVec.toInt_sdiv]
    have hab := Int.natAbs_tdiv_le_natAbs a.toInt b.toInt
    have h3 := BitVec.le_toInt a
    have h4 := @BitVec.toInt_lt 32 a
    split
    · rename_i hge
      have hge' : a.toInt.tdiv b.toInt ≥ 2147483648 := of_decide_eq_true hge
      have : a.toInt.tdiv b.toInt = 2147483648 := by simp at h3 h4; omega
      rw [this]; decide
    · rename_i hlt
      rw [BitVec.toInt_ofInt]

/-! ## Sail's privileges and small comparisons -/

def privNat : Privilege → Nat
  | .User => 0 | .VirtualUser => 1 | .Supervisor => 2 | .VirtualSupervisor => 3 | .Machine => 4

theorem priv_beq (p q : Privilege) : (p == q) = (privNat p == privNat q) := by
  cases p <;> cases q <;> rfl

theorem privToSail_user : privToSail .user = .User := rfl
theorem privToSail_supervisor : privToSail .supervisor = .Supervisor := rfl
theorem privToSail_machine : privToSail .machine = .Machine := rfl

theorem privToSail_beq_machine (p : LIFTRV.Priv) : (privToSail p == Privilege.Machine) = (p == .machine) := by
  cases p <;> rfl

theorem sail_csrop_CSRRW_beq : (csrop.CSRRW == csrop.CSRRW) = true := rfl
theorem sail_csrop_CSRRS_beq : (csrop.CSRRS == csrop.CSRRW) = false := rfl
theorem sail_csrop_CSRRC_beq : (csrop.CSRRC == csrop.CSRRW) = false := rfl
theorem sail_amoop_AMOCAS_beq (op : RV64_Arch_Model.amoop) (h : op ≠ .AMOCAS) : (amoopToSail op == amoop.AMOCAS) = false := by
  cases op <;> first | rfl | exact absurd rfl h

theorem bv_zero_eq (n : Nat) : BitVec.zero n = 0#n := rfl

theorem amo_swap_cas : (amoop.AMOSWAP == amoop.AMOCAS) = false := rfl
theorem amo_add_cas : (amoop.AMOADD == amoop.AMOCAS) = false := rfl
theorem amo_xor_cas : (amoop.AMOXOR == amoop.AMOCAS) = false := rfl
theorem amo_and_cas : (amoop.AMOAND == amoop.AMOCAS) = false := rfl
theorem amo_or_cas : (amoop.AMOOR == amoop.AMOCAS) = false := rfl
theorem amo_min_cas : (amoop.AMOMIN == amoop.AMOCAS) = false := rfl
theorem amo_max_cas : (amoop.AMOMAX == amoop.AMOCAS) = false := rfl
theorem amo_minu_cas : (amoop.AMOMINU == amoop.AMOCAS) = false := rfl
theorem amo_maxu_cas : (amoop.AMOMAXU == amoop.AMOCAS) = false := rfl

theorem sail_regidx_beq_zreg (r : BitVec 5) : (regidx.Regidx r == zreg) = (r == 0#5) := by
  simp only [zreg, beq_iff_eq, regidx.Regidx.injEq]
  rfl

theorem regidx_beq_regidx (r q : BitVec 5) : (regidx.Regidx r == regidx.Regidx q) = (r == q) := rfl

theorem update0_eq (t : BitVec 64) : Sail.BitVec.update t 0 0#1 = t &&& 0xFFFFFFFFFFFFFFFE#64 := by
  simp only [Sail.BitVec.update, Sail.BitVec.updateSubrange']
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp [BitVec.getLsbD_and, Bool.and_comm]

/-- Bit 0 of a doubleword with bit 0 cleared (JALR's target) is 0. -/
theorem and_mask_bit0 (t : BitVec 64) : (t &&& 0xFFFFFFFFFFFFFFFE#64).getLsbD 0 = false := by
  simp

/-- WFI's `mstatus.TW`, in Sail's spelling: a bit of the CSR read `sailRdCsr s 0x300`. -/
theorem sail_get_Mstatus_TW_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions._get_Mstatus_TW v = v.extractLsb' 21 1 := by
  simp [LeanRV64IMAC.Functions._get_Mstatus_TW, Sail.BitVec.extractLsb, BitVec.extractLsb]

/-- SRET's `mstatus.TSR`, as `TW`. -/
theorem sail_get_Mstatus_TSR_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions._get_Mstatus_TSR v = v.extractLsb' 22 1 := by
  simp [LeanRV64IMAC.Functions._get_Mstatus_TSR, Sail.BitVec.extractLsb, BitVec.extractLsb]

/-- SFENCE.VMA's `match` on `mstatus.TVM` (`| 1 => … | _ => …`) as an `if`. -/
theorem sfence_tvm_match {α : Type} (x : BitVec 1) (a : Unit → α) (b : BitVec 1 → α) :
    LeanRV64IMAC.Functions.execute_SFENCE_VMA.match_1 (fun _ => α) x a b = if x = 1#1 then a () else b x := by
  unfold LeanRV64IMAC.Functions.execute_SFENCE_VMA.match_1
  split
  · subst_vars; rfl
  · simp_all

/-- A one-bit field is 1 when its bit is set (the proofs' normal form of SFENCE.VMA's TVM test). -/
theorem extractLsb'_one_eq_one {w : Nat} (x : BitVec w) (i : Nat) :
    (x.extractLsb' i 1 = 1#1) = (x.getLsbD i = true) := by
  apply propext
  constructor
  · intro h
    have := congrArg (fun v : BitVec 1 => v.getLsbD 0) h
    simpa using this
  · intro h
    apply BitVec.eq_of_getLsbD_eq
    intro j hj
    have : j = 0 := by omega
    subst this
    simpa using h

/-- SFENCE.VMA's `mstatus.TVM`, as `TW`. -/
theorem sail_get_Mstatus_TVM_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions._get_Mstatus_TVM v = v.extractLsb' 20 1 := by
  simp [LeanRV64IMAC.Functions._get_Mstatus_TVM, Sail.BitVec.extractLsb, BitVec.extractLsb]

theorem writeReg_apply_s (r : Register) (v : RegisterType r) (s : St) :
    (Sail.writeReg r v : SailM PUnit) s = .ok () (s.setReg r v) := writeReg_apply_r r v s


/-- The product of two signed values truncated to their own width is the product (MULW at 32 bits). -/
theorem ofInt_mul_toInt_same {w : Nat} (a b : BitVec w) : BitVec.ofInt w (a.toInt * b.toInt) = a * b := by
  rw [BitVec.ofInt_mul, BitVec.ofInt_toInt, BitVec.ofInt_toInt]

/-! ## `sailIface64`'s reads, for the proofs (its writes and memory calls stay calls) -/

theorem sailIface64_pc (s : St) : sailIface64.pc s = sailPc s := rfl
theorem sailIface64_npc (s : St) : sailIface64.npc s = sailNpc s := rfl
theorem sailIface64_rdReg (s : St) (r : BitVec 5) : sailIface64.rdReg s r = sailRdReg s r := rfl
theorem sailIface64_rdCsr (s : St) (c : BitVec 12) : sailIface64.rdCsr s c = sailRdCsr s c := rfl
theorem sailIface64_csrOK (s : St) (c : BitVec 12) (w : Bool) : sailIface64.csrOK s c w = sailCheck s c (sailPriv s) w := rfl
theorem sailIface64_priv (s : St) :
    sailIface64.priv s = (RV64_Arch_Model.privLevel_to_bits (sailPriv s)).setWidth 64 := rfl

/-- Sail's power on integers (`^i`) takes the exponent's `toNat`. -/
theorem sail_int_pow (x n : Int) : x ^ n = x ^ n.toNat := rfl

/-! ## The reading's configuration -/

/-- **What the reading needs to know about Sail's RV64 model** (`isem_read_table`, `LIFT/ISemRead.lean`). -/
def sailRead64 : LIFT.ISemReify.ReadConfig where
  sig := ``isemSig64
  cause := ``RV64_Arch_Model.ExceptionType
  instr := ``RV64_Arch_Model.Instr
  iface := ``sailIface64
  run := ``sailRun64
  simp := #[
    -- Sail's instructions and the helpers they call
    ``Instr.toSail, ``uopToSail, ``bopToSail, ``iopToSail, ``sopToSail, ``ropToSail, ``ropwToSail, ``sopwToSail,
    ``csropToSail, ``amoopToSail, ``mulopToSail,
    ``LeanRV64IMAC.Functions.execute, ``execute_UTYPE, ``execute_JAL, ``execute_JALR, ``execute_BTYPE,
    ``execute_ITYPE, ``execute_SHIFTIOP, ``execute_RTYPE, ``execute_LOAD, ``execute_STORE, ``execute_ADDIW,
    ``execute_RTYPEW, ``execute_SHIFTIWOP, ``execute_FENCE, ``execute_MUL, ``execute_DIV, ``execute_REM,
    ``execute_MULW, ``execute_DIVW, ``execute_REMW, ``execute_AMO, ``execute_LOADRES, ``execute_STORECON,
    ``execute_ECALL, ``execute_EBREAK, ``execute_WFI, ``execute_SRET, ``execute_MRET, ``execute_FENCEI,
    ``execute_SFENCE_VMA, ``LeanRV64IMAC.Functions.asidlen, ``LIFTRV64Sail.ISem.sfenceEnc,
    ``LeanRV64IMAC.Functions.execute_FENCE_TSO, ``execute_FENCEI_RESERVED, ``LeanRV64IMAC.Functions.execute_FENCE_RESERVED,
    ``execute_ILLEGAL, ``execute_CSRReg, ``execute_CSRImm, ``LeanRV64IMAC.Functions.doCSR, ``ext_check_CSR,
    ``ext_check_xret_priv, ``LeanRV64IMAC.Functions.RETIRE_SUCCESS, ``LeanRV64IMAC.Functions.extend_value,
    ``effective_fence_set, ``Sail.ConcurrencyInterfaceV1.sail_barrier, ``PreSail.ConcurrencyInterfaceV1.sail_barrier,
    -- the monad, by rewriting
    ``sail_bind_apply, ``sail_pure_apply, ``assert_true,
    -- Sail's spellings
    ``sign_extend, ``zero_extend, ``Sail.BitVec.signExtend, ``Sail.BitVec.zeroExtend, ``Sail.BitVec.extractLsb,
    ``trunc, ``Sail.BitVec.truncate, ``zeros, ``bv_zero_eq, ``BitVec.extractLsb, ``BitVec.zeroExtend, ``BitVec.truncate,
    ``zopz0zI_s_eq, ``zopz0zK_s_eq, ``zopz0zKzJ_s_eq, ``zopz0zI_u_eq, ``zopz0zK_u_eq, ``zopz0zKzJ_u_eq,
    ``bool_to_bits_ofBool, ``bool_bits_forwards_ofBool, ``Sail.shift_bits_left, ``Sail.shift_bits_right,
    ``sail_shift_bits_right_arith64, ``sail_shift_bits_right_arith32, ``to_bits_truncate_ofInt,
    ``Sail.BitVec.toNatInt, ``Int.ofNat_eq_natCast, ``LeanRV64IMAC.Functions.not, ``sail_int_pow, ``decide_true,
    ``decide_false, ``update0_eq, ``and_mask_bit0, ``is_aligned_vaddr_eq,
    ``LeanRV64IMAC.Functions.log2_xlen, ``LeanRV64IMAC.Functions.xlen, ``LeanRV64IMAC.Functions.xlen_bytes,
    ``sail_divu, ``sail_remu, ``sail_rem, ``sail_div64, ``sail_div32, ``ofInt_mul_toInt_same,
    ``LIFT.ISem.ofBool_beq_one, ``LIFT.ISem.extractLsb'_beq_one, ``LIFT.ISem.decide_toInt_lt,
    ``LIFT.ISem.decide_toInt_ge, ``LIFT.ISem.decide_toNat_lt, ``LIFT.ISem.decide_toNat_ge,
    ``LIFT.ISem.toNat_mod_beq_zero, ``LIFT.ISem.ofInt_mul_toInt_lo, ``LIFT.ISem.ofInt_mul_toInt_hi,
    ``LIFT.ISem.ofInt_mul_toInt_toNat_hi, ``LIFT.ISem.ofInt_mul_toNat_hi, ``LIFT.ISem.getElem!_eq_getLsbD',
    ``Sail.BitVec.access, ``bit_to_bool,
    -- the system instructions
    ``sail_csrop_CSRRW_beq, ``sail_csrop_CSRRS_beq, ``sail_csrop_CSRRC_beq, ``sail_regidx_beq_zreg, ``bne,
    ``amo_swap_cas, ``amo_add_cas, ``amo_xor_cas, ``amo_and_cas, ``amo_or_cas, ``amo_min_cas, ``amo_max_cas,
    ``amo_minu_cas, ``amo_maxu_cas,
    ``privToSail_user, ``privToSail_supervisor, ``privToSail_machine, ``privToSail_beq_machine,
    ``LeanRV64IMAC.Functions._get_Mstatus_TW, ``LeanRV64IMAC.Functions._get_Mstatus_TSR,
    ``LeanRV64IMAC.Functions._get_Mstatus_TVM, ``trapPriv, ``ctlToSail, ``excToSail,
    ``BitVec.getLsbD_extractLsb', ``Nat.zero_add, ``Nat.reduceLT, ``reduceCtorEq, ``beq_self_eq_true,
    -- Booleans
    ``Bool.false_eq_true, ``Bool.true_and, ``Bool.and_true, ``Bool.false_and, ``Bool.and_false,
    ``Bool.not_true, ``Bool.not_false, ``Bool.or_false, ``Bool.false_or, ``Bool.true_or, ``Bool.or_true,
    ``Bool.not_not, ``Bool.true_eq_false, ``BitVec.or_zero, ``Nat.mod_one, ``eq_self_iff_true, ``ite_true,
    ``ite_false,
    -- the access widths of `SailPrim`'s memory fields
    ``true_or, ``or_true, ``false_or, ``or_false, ``Nat.reduceEqDiff]
  proofSimp := #[``sailRes, ``toResult, ``resToSail, ``excToSail, ``ctlToSail, ``privToSail, ``trapPriv,
    ``sailIface64_pc, ``sailIface64_npc, ``sailIface64_rdReg, ``sailIface64_rdCsr, ``sailIface64_csrOK,
    ``sailIface64_priv, ``RV64_Arch_Model.privLevel_to_bits, ``LIFTRV64Sail.ISem.resValidCsr, ``LIFTRV64Sail.ISem.resAddrCsr]
  regRead := ``sailRdReg
  regWrite := ``LIFT.ISem.Iface.wrReg
  pcWrite := ``LIFT.ISem.Iface.setPc
  -- misa (the jumps' C; S and U enabled), mstatus (WFI's TW, SRET's TSR, SFENCE.VMA's TVM), the reservation's valid
  -- bit and address (SC), sepc (SRET's return pc), menvcfg and senvcfg (FIOM)
  csrs := #[0x301, 0x300, 0x8C0, 0x8C1, 0x141, 0x30A, 0x10A]
  memRead := ``LIFT.ISem.Iface.rdMem
  memReadArgs := (4, 6, 5)
  memWrite := ``LIFT.ISem.Iface.wrMem
  memWriteArgs := (4, 6, 5, 7)
  resultOk := ``EStateM.Result.ok
  retire := ``ExecutionResult.Retire_Success
  trap := ``ExecutionResult.Memory_Exception
  privRead := ``sailPriv
  privCases := #[(``LIFTRV.Priv.user, 0), (``LIFTRV.Priv.supervisor, 1), (``LIFTRV.Priv.machine, 3)]
  csrCheck := ``sailCheck
  toResult := ``sailRes
  hypUnfold := #[``ReadSide, ``AmoOK]
  hypLemmas := #[``SailPrim.rX, ``SailPrim.readPC, ``SailPrim.archPc, ``SailPrim.nextPc, ``SailPrim.priv,
    ``SailPrim.mstatus, ``SailPrim.cES, ``SailPrim.cEU, ``SailPrim.elp, ``SailPrim.fiom, ``SailPrim.jump,
    ``SailPrim.vread, ``SailPrim.vwrite, ``SailPrim.vreadRes, ``SailPrim.vwriteRes, ``SailPrim.amoAddr, ``SailPrim.rXrw,
    ``SailPrim.amoTrans, ``SailPrim.amoEa, ``SailPrim.amoRead, ``SailPrim.amoWrite, ``SailPrim.check,
    ``SailPrim.sret, ``SailPrim.flush]
  readSimp := #[``vreadS, ``vwriteS, ``vreadResS, ``vwriteResS, ``amoReadS, ``amoWriteS, ``wX_bits_i,
    ``set_next_pc_i, ``writeReg_apply_s, ``cancel_reservation_i, ``sail_get_Mstatus_TW_eq, ``sail_get_Mstatus_TSR_eq,
    ``sail_get_Mstatus_TVM_eq, ``sfence_tvm_match, ``regidx_beq_regidx, ``sailFiom,
    ``execute_C_ADDI4SPN, ``execute_C_LW, ``execute_C_LD, ``execute_C_SW, ``execute_C_SD, ``execute_C_ADDI,
    ``execute_C_ADDIW, ``execute_C_LI, ``execute_C_ADDI16SP, ``execute_C_LUI, ``execute_C_SRLI, ``execute_C_SRAI,
    ``execute_C_ANDI, ``execute_C_SUB, ``execute_C_XOR, ``execute_C_OR, ``execute_C_AND, ``execute_C_SUBW,
    ``execute_C_ADDW, ``execute_C_J, ``execute_C_BEQZ, ``execute_C_BNEZ, ``execute_C_SLLI, ``execute_C_LWSP,
    ``execute_C_LDSP, ``execute_C_SWSP, ``execute_C_SDSP, ``execute_C_JR, ``execute_C_JALR, ``execute_C_MV,
    ``execute_C_EBREAK, ``execute_C_ADD, ``execute_C_NOP, ``execute_C_ILLEGAL,
    ``LeanRV64IMAC.Functions.creg2reg_idx, ``LeanRV64IMAC.Functions.zreg, ``LeanRV64IMAC.Functions.ra,
    ``LeanRV64IMAC.Functions.sp]
  readExclude := #[``LeanRV64IMAC.Functions._get_Mstatus_TW, ``LeanRV64IMAC.Functions._get_Mstatus_TSR,
    ``LeanRV64IMAC.Functions._get_Mstatus_TVM]
  iface2 := ``sailIface64
  actCsrRead := ``LeanRV64IMAC.Functions.read_CSR
  actCsrWrite := ``LeanRV64IMAC.Functions.write_CSR
  csrWriteOk := ``Sail.Result.Ok
  actXret := ``LeanRV64IMAC.Functions.exception_handler
  noops := #[``LeanRV64IMAC.Functions.csr_id_read_callback, ``LeanRV64IMAC.Functions.csr_id_write_callback]

/-- The bridge's proof of each reading (`isem_read_table … prove`): the reading's simp set with the reading's
lemmas and with Sail's priv comparisons as numbers, the hypotheses' lemmas, and the memory calls of
`sailIface64` case-split on both sides. -/
def sailReadProof64 : LIFT.ISemReify.BridgeConfig :=
  { sailRead64.toBridgeConfig with
    simp := sailRead64.simp ++ sailRead64.readSimp.filter (fun n => ![``sail_get_Mstatus_TW_eq,
      ``sail_get_Mstatus_TSR_eq, ``sail_get_Mstatus_TVM_eq, ``sailFiom].contains n) ++
      #[``priv_beq, ``privNat, ``extractLsb'_one_eq_one]
    hypUnfold := sailRead64.hypUnfold ++ #[``LeanRV64IMAC.Functions.creg2reg_idx, ``LeanRV64IMAC.Functions.zreg,
      ``BitVec.zeroExtend] }

end LIFTRV64Sail.Sail_Bridge
