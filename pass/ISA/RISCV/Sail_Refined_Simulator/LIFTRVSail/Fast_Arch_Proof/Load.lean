/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: loads

Loads on the fast path: `vmem_read` of an aligned RAM address outside the HTIF window is
`readBytes` of the view, which equals `rd8`, `rd16` or `rd32`, sign- or zero-extended.
-/
import LIFTRVSail.Fast_Arch_Proof.Branch
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

theorem readBytes_one (mem : LIFT.Mem) (a : Nat) : readBytes mem 1 a = mem a := by
  apply BitVec.eq_of_toNat_eq; simp [readBytes, BitVec.toNat_append]

theorem readBytes_four (mem : LIFT.Mem) (a : Nat) :
    readBytes mem 4 a = (mem (a + 3) ++ mem (a + 2)) ++ (mem (a + 1) ++ mem a) := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [readBytes]
  bits32 i hi <;> (simp only [BitVec.getLsbD_append, BitVec.getLsbD_cast, Nat.add_assoc] <;>
    (try simp (config := { decide := true })))

theorem rd8_view (pages : Pages) (hp : PagesOK pages) (a : UInt32) :
    (rd8 pages a).toBitVec = viewMem pages a.toNat := by
  rw [rd8_eq pages hp]; unfold viewMem; simp [a.toNat_lt]

theorem concat2 (b0 b1 : UInt8) :
    (b0.toUInt16 ||| (b1.toUInt16 <<< 8)).toBitVec = b1.toBitVec ++ b0.toBitVec := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [UInt16.toBitVec_or, UInt16.toBitVec_shiftLeft, UInt8.toBitVec_toUInt16, BitVec.getLsbD_or,
    BitVec.getLsbD_append, BitVec.getLsbD_setWidth]
  rw [show ((8 : UInt16).toBitVec % 16 : BitVec 16) = 8#16 from by decide]
  have : i < 16 := hi
  rcases (by omega : i < 8 ∨ 8 ≤ i) with h | h
  · simp [h, BitVec.shiftLeft_eq', show i < 16 by omega]
  · simp [h, show ¬ (i < 8) by omega, BitVec.shiftLeft_eq', show i < 16 by omega]

theorem rd16_view (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 2 = 0) :
    (rd16 pages a).toBitVec = viewMem pages (a.toNat + 1) ++ viewMem pages a.toNat := by
  have hlt := a.toNat_lt
  have hi : (a >>> 12).toUSize < pages.usize := by
    rw [lt_usize_iff _ _ (pages_size_lt _ hp), idx_toNat, hp.1]; unfold nPages; omega
  unfold rd16
  rw [dite_eq_left_of_eq_true (eq_true hi)]
  simp only [Array.uget, idx_toNat]
  have hq := hp.2 (a.toNat / 4096) (by rw [hp.1]; unfold nPages; omega)
  rw [pget_bget _ hq, pget_bget _ hq, off_toNat, off_add_toNat a 1 (by omega), concat2]
  unfold viewMem
  simp only [show a.toNat + 1 < 2 ^ 32 by omega, hlt, ↓reduceIte]
  rw [byteAt_page pages hp a 1 (by omega)]
  have : byteAt pages a.toNat = byteAt pages (a.toNat + 0) := rfl
  rw [this, byteAt_page pages hp a 0 (by omega)]
  simp only [Nat.add_zero]

theorem mem_read_pre (m : M) (t : AccessType) (p : physaddr) (n : Nat) :
    mem_read (preExec m) t p n = mem_read (view m).1 t p n := rfl

/-- A load the fast path makes: aligned, in RAM, outside the HTIF window. -/
theorem vmem_read_ram (m : M) (h : Inv m) (rs : UInt32) (hrs : rs.toNat < 32) (off : BitVec 32) (width : Nat)
    (ea : UInt32) (hea : (rget m.x rs).toBitVec + off = ea.toBitVec) (hal : ea.toNat % width = 0)
    (hw : width = 1 ∨ width = 2 ∨ width = 4) (hge : 0x80000000 ≤ ea.toNat) (hok : hOK m.k ea = true) :
    vmem_read (preExec m) (rs.toBitVec.setWidth 5) off width .Read = .Ok (readBytes (viewMem m.pages) width ea.toNat) := by
  have hlt := ea.toNat_lt
  unfold vmem_read ext_data_get_addr
  rw [rX_bits_view _ m.x h.xsize h.x0 rfl rs hrs, hea]
  have hmis : check_misaligned ea.toBitVec width = false := by
    unfold check_misaligned plat_enable_misaligned_access is_aligned_vaddr
    simp [hal]
  simp only [hmis, Bool.false_eq_true, ↓reduceIte, translateAddr_eq]
  have hw4 : width ≤ 4 := by rcases hw with rfl | rfl | rfl <;> omega
  have hend : ea.toNat + width ≤ 2 ^ 32 := by rcases hw with rfl | rfl | rfl <;> omega
  rw [mem_read_pre, mem_read_ram m h ea ea width (Nat.le_refl _) (by omega) hge hend hok]

/-- `execute_LOAD` written with its read. -/
theorem execute_LOAD_eq (m : Machine) (imm : BitVec 12) (rs1 rd : regidx) (u : Bool) (width : Nat) :
    execute m (.LOAD imm rs1 rd u width) =
      match vmem_read m rs1 (imm.signExtend 32) width .Read with
      | .Ok data => (RETIRE_SUCCESS, wX_bits m rd (extend_value u data))
      | .Err e => (e, m) := by
  rw [execute_eq_hand]; rfl

theorem and_mask_mod (a : UInt32) (k : Nat) (hk : k ≤ 2) (h : a &&& UInt32.ofNat (2 ^ k - 1) = 0) :
    a.toNat % 2 ^ k = 0 := by
  have := congrArg UInt32.toNat h
  rw [UInt32.toNat_and, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (by
    have : 2 ^ k ≤ 4 := Nat.pow_le_pow_right (by decide) hk
    omega), Nat.and_two_pow_sub_one_eq_mod] at this
  exact this

/-- A load on the fast path. -/
theorem load_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (u : Bool) (width : Nat) (hw : width = 1 ∨ width = 2 ∨ width = 4) (hop : opOf (rd32 m.pages m.pc) = 0x03)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .LOAD ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5)
        ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) u width)
    (hal : (rget m.x (rs1Of (rd32 m.pages m.pc)) + immI (rd32 m.pages m.pc)).toNat % width = 0)
    (hge : 0x80000000 ≤ (rget m.x (rs1Of (rd32 m.pages m.pc)) + immI (rd32 m.pages m.pc)).toNat)
    (hok : hOK m.k (rget m.x (rs1Of (rd32 m.pages m.pc)) + immI (rd32 m.pages m.pc)) = true)
    (v : UInt32)
    (hv : extend_value u (readBytes (viewMem m.pages) width
      (rget m.x (rs1Of (rd32 m.pages m.pc)) + immI (rd32 m.pages m.pc)).toNat) = v.toBitVec) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdOf (rd32 m.pages m.pc)) v)
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec _ _ (rdOf_lt _)
  rw [execute_LOAD_eq, vmem_read_ram m h _ (rs1Of_lt _) _ width _ (by rw [← immI_eq, UInt32.toBitVec_add]) hal hw hge hok]
  simp only [hv]

theorem sext8_eq (b : UInt8) : (sext8 b).toBitVec = b.toBitVec.signExtend 32 := by
  unfold sext8; rw [Int32.toBitVec_toUInt32, Int8.toBitVec_toInt32, UInt8.toBitVec_toInt8]
theorem sext16_eq (b : UInt16) : (sext16 b).toBitVec = b.toBitVec.signExtend 32 := by
  unfold sext16; rw [Int32.toBitVec_toUInt32, Int16.toBitVec_toInt32, UInt16.toBitVec_toInt16]
theorem mask1_mod2 (a : UInt32) (h : a &&& 1 = 0) : a.toNat % 2 = 0 :=
  and_mask_mod a 1 (by decide) (by simpa using h)

end LIFTRVSail.Fast_Arch_Proof
