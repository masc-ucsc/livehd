/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: branches, JAL and JALR

Branches (taken or not), JAL and JALR on the fast path. A jump the fast path takes cannot fault
(`jump_ok`: its target has bit 1 clear, or C is on).
-/
import LIFTRVSail.Fast_Arch_Proof.Itype
import LIFTRVSail.Fast_Arch_Proof.Imm2
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

/-- `execute_BTYPE`'s condition. -/
def takenVal (op : bop) (a b : BitVec 32) : Bool :=
  match op with
  | .BEQ => a == b
  | .BNE => a != b
  | .BLT => decide (a.toInt < b.toInt)
  | .BGE => decide (a.toInt ≥ b.toInt)
  | .BLTU => decide (a.toNat < b.toNat)
  | .BGEU => decide (a.toNat ≥ b.toNat)

theorem execute_BTYPE_eq (m : Machine) (imm : BitVec 13) (rs2 rs1 : regidx) (op : bop) :
    execute m (.BTYPE imm rs2 rs1 op) =
      if takenVal op (rX_bits m rs1) (rX_bits m rs2) then jump_to m (m.pc + imm.signExtend 32) else (RETIRE_SUCCESS, m) := by
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE takenVal; cases op <;> rfl

theorem zca_eq (a : Machine) : currentlyEnabled a .Ext_Zca = a.csr.misa.getLsbD 2 := by
  unfold currentlyEnabled hartSupports _get_Misa_C
  simp only [Bool.true_and, Bool.not_true, Bool.or_false]
  erw [extract1_eq_one]

/-- A jump the fast path takes cannot fault. -/
theorem jump_ok (a : Machine) (k : K) (hm : a.csr.misa = k.misa.toBitVec) (t : UInt32) (h : jumpOK k t = true) :
    jump_to a t.toBitVec = (RETIRE_SUCCESS, set_next_pc a t.toBitVec) := by
  unfold jump_to
  have : (access t.toBitVec 1 == 1#1 && !currentlyEnabled a .Ext_Zca) = false := by
    rw [zca_eq, hm, access_of _ _ (by decide)]
    unfold jumpOK at h
    rcases Bool.or_eq_true_iff.mp h with h1 | h1
    · have e := (bit_test t 1 (by decide))
      rw [show UInt32.ofNat (2 ^ 1) = 2 from rfl, h1] at e
      have : t.toBitVec.getLsbD 1 = false := by simpa using e.symm
      rw [this]; rfl
    · have e := (bit_test k.misa 2 (by decide))
      rw [show UInt32.ofNat (2 ^ 2) = 4 from rfl] at e
      have : k.misa.toBitVec.getLsbD 2 = true := by
        simp only [bne_iff_ne, ne_eq] at h1
        cases hb : k.misa.toBitVec.getLsbD 2
        · rw [hb] at e; simp at e; exact absurd e h1
        · rfl
      rw [this]; simp
  rw [this]; rfl

theorem taken_beq (a b : UInt32) : takenVal .BEQ a.toBitVec b.toBitVec = (a == b) := by
  simp only [takenVal]; rw [Bool.eq_iff_iff]; simp [UInt32.toBitVec_inj]
theorem taken_bne (a b : UInt32) : takenVal .BNE a.toBitVec b.toBitVec = (a != b) := by
  simp only [takenVal]; rw [Bool.eq_iff_iff]; simp [UInt32.toBitVec_inj]
theorem taken_blt (a b : UInt32) : takenVal .BLT a.toBitVec b.toBitVec = slt32 a b := by
  have := rtype_slt a b
  simp only [rtypeVal, bool_bits] at this
  simp only [takenVal]
  cases h1 : slt32 a b <;> cases h2 : decide (a.toBitVec.toInt < b.toBitVec.toInt) <;> simp_all <;>
    exact absurd (congrArg (·.toNat) this) (by decide)
theorem taken_bge (a b : UInt32) : takenVal .BGE a.toBitVec b.toBitVec = !slt32 a b := by
  rw [← taken_blt]; simp only [takenVal]; rw [Bool.eq_iff_iff]; simp
theorem taken_bltu (a b : UInt32) : takenVal .BLTU a.toBitVec b.toBitVec = decide (a < b) := by
  simp only [takenVal]; simp [UInt32.lt_iff_toNat_lt]
theorem taken_bgeu (a b : UInt32) : takenVal .BGEU a.toBitVec b.toBitVec = !decide (a < b) := by
  simp only [takenVal]; simp [UInt32.lt_iff_toNat_lt]; rw [Bool.eq_iff_iff]; simp

theorem preExec_after (m : M) : afterExec (view m).1 (m.pc + 4) m.x m.pages = preExec m := by
  simp only [afterExec, preExec, set_next_pc, view, pc4_toBitVec]

/-- A branch on the fast path, not taken. -/
theorem branch_not (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : bop) (imm : BitVec 13) (rs2 rs1 : UInt32) (hop : opOf (rd32 m.pages m.pc) = 0x63)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .BTYPE imm (rs2.toBitVec.setWidth 5) (rs1.toBitVec.setWidth 5) op)
    (htk : takenVal op (rX_bits (preExec m) (rs1.toBitVec.setWidth 5)) (rX_bits (preExec m) (rs2.toBitVec.setWidth 5)) = false) :
    RSpec m (fin (m.pc + 4) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec (m.pc + 4) m.x m.pages h.xsize h.x0 h.pages
  rw [execute_BTYPE_eq, htk, preExec_after]; rfl

/-- A branch on the fast path, taken, to a target that cannot fault. -/
theorem branch_taken (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : bop) (imm : BitVec 13) (rs2 rs1 : UInt32) (hop : opOf (rd32 m.pages m.pc) = 0x63)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .BTYPE imm (rs2.toBitVec.setWidth 5) (rs1.toBitVec.setWidth 5) op)
    (htk : takenVal op (rX_bits (preExec m) (rs1.toBitVec.setWidth 5)) (rX_bits (preExec m) (rs2.toBitVec.setWidth 5)) = true)
    (t : UInt32) (ht : m.pc.toBitVec + imm.signExtend 32 = t.toBitVec) (hj : jumpOK m.k t = true) :
    RSpec m (fin t m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t m.x m.pages h.xsize h.x0 h.pages
  rw [execute_BTYPE_eq, htk]
  simp only [↓reduceIte]
  rw [show (preExec m).pc = m.pc.toBitVec from rfl, ht, jump_ok _ m.k rfl t hj]
  simp only [afterExec, preExec, set_next_pc, view]

/-- JAL on the fast path, to a target that cannot fault. -/
theorem jal_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (imm : BitVec 21) (rd : UInt32) (hrd : rd.toNat < 32) (hop : opOf (rd32 m.pages m.pc) = 0x6f)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .JAL imm (rd.toBitVec.setWidth 5))
    (t : UInt32) (ht : m.pc.toBitVec + imm.signExtend 32 = t.toBitVec) (hj : jumpOK m.k t = true) :
    RSpec m (fin t (rset m.x rd (m.pc + 4)) m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ m.pages
    (rset_size _ h.xsize _ _ hrd) (rset_zero _ h.xsize h.x0 _ _ hrd) h.pages
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_JAL
  dsimp only
  rw [show (preExec m).pc = m.pc.toBitVec from rfl, ht, jump_ok _ m.k rfl t hj]
  simp only
  rw [show (preExec m).nextPC = (m.pc + 4).toBitVec from (pc4_toBitVec _).symm,
    wX_bits_view _ m.x h.xsize rfl rd hrd]
  simp only [afterExec, preExec, set_next_pc, view]

/-- JALR on the fast path, to a target that cannot fault. -/
theorem jalr_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (rd rs1 : UInt32) (hrd : rd.toNat < 32) (hrs1 : rs1.toNat < 32) (hop : opOf (rd32 m.pages m.pc) = 0x67)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .JALR ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20) (rs1.toBitVec.setWidth 5) (rd.toBitVec.setWidth 5))
    (hj : jumpOK m.k ((rget m.x rs1 + immI (rd32 m.pages m.pc)) &&& 0xFFFFFFFE) = true) :
    RSpec m (fin ((rget m.x rs1 + immI (rd32 m.pages m.pc)) &&& 0xFFFFFFFE) (rset m.x rd (m.pc + 4)) m.pages
      m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec _ _ m.pages
    (rset_size _ h.xsize _ _ hrd) (rset_zero _ h.xsize h.x0 _ _ hrd) h.pages
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_JALR
  dsimp only
  rw [rX_bits_view _ m.x h.xsize h.x0 rfl _ hrs1, ← immI_eq, ← UInt32.toBitVec_add, clear_bit0,
    jump_ok _ m.k rfl _ hj]
  simp only
  rw [show (preExec m).nextPC = (m.pc + 4).toBitVec from (pc4_toBitVec _).symm,
    wX_bits_view _ m.x h.xsize rfl rd hrd]
  simp only [afterExec, preExec, set_next_pc, view]

/-- The branch arm of `stepF`: taken (to `t`, unless it can fault) or not. -/
theorem branch_case (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : bop) (imm : BitVec 13) (rs2 rs1 : UInt32) (hop : opOf (rd32 m.pages m.pc) = 0x63)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .BTYPE imm (rs2.toBitVec.setWidth 5) (rs1.toBitVec.setWidth 5) op) (p : Prop) [Decidable p]
    (hc : takenVal op (rX_bits (preExec m) (rs1.toBitVec.setWidth 5)) (rX_bits (preExec m) (rs2.toBitVec.setWidth 5)) = decide p)
    (t : UInt32) (ht : m.pc.toBitVec + imm.signExtend 32 = t.toBitVec) :
    RSpec m (if p then
        (if jumpOK m.k t = true then fin t m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k
         else slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k)
      else fin (m.pc + 4) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  by_cases hp : p
  · simp only [hp, ↓reduceIte]
    have hc' := hc; rw [decide_eq_true hp] at hc'
    split
    · exact branch_taken m h hirq hpc op imm rs2 rs1 hop hdec hc' t ht ‹_›
    · exact slowF_spec m h
  · simp only [hp, ↓reduceIte]
    have hc' := hc; rw [decide_eq_false hp] at hc'
    exact branch_not m h hirq hpc op imm rs2 rs1 hop hdec hc'

/-- The same, with the arms the other way round (BGE, BGEU). -/
theorem branch_case' (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : bop) (imm : BitVec 13) (rs2 rs1 : UInt32) (hop : opOf (rd32 m.pages m.pc) = 0x63)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .BTYPE imm (rs2.toBitVec.setWidth 5) (rs1.toBitVec.setWidth 5) op) (p : Prop) [Decidable p]
    (hc : takenVal op (rX_bits (preExec m) (rs1.toBitVec.setWidth 5)) (rX_bits (preExec m) (rs2.toBitVec.setWidth 5)) = !decide p)
    (t : UInt32) (ht : m.pc.toBitVec + imm.signExtend 32 = t.toBitVec) :
    RSpec m (if p then fin (m.pc + 4) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k
      else (if jumpOK m.k t = true then fin t m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k
         else slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k)) := by
  by_cases hp : p
  · simp only [hp, ↓reduceIte]
    have hc' := hc; rw [decide_eq_true hp] at hc'
    exact branch_not m h hirq hpc op imm rs2 rs1 hop hdec hc'
  · simp only [hp, ↓reduceIte]
    have hc' := hc; rw [decide_eq_false hp] at hc'
    split
    · exact branch_taken m h hirq hpc op imm rs2 rs1 hop hdec hc' t ht ‹_›
    · exact slowF_spec m h

end LIFTRVSail.Fast_Arch_Proof
