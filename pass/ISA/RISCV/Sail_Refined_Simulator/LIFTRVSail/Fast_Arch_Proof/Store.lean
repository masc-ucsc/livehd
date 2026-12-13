/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: stores

Stores on the fast path: a word or half-word store is byte stores in increasing address order
(`wr32_eq`, `wr16_eq`), so `viewMem` after it is `writeBytes`, what `Arch_Model`'s `write_ram` does.
-/
import LIFTRVSail.Fast_Arch_Proof.MulDiv
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

theorem modPage_comp (pages : Pages) (hp : PagesOK pages) (i : USize) (hi : i.toNat < pages.size)
    (f g : ByteArray → ByteArray) (hf : ∀ p, p.size = 4096 → (f p).size = 4096) :
    modPage (modPage pages i f) i g = modPage pages i (g ∘ f) := by
  have hs := pages_size_lt _ hp
  rw [modPage_eq _ _ _ hs hi]
  have hs' : (pages.set i.toNat (f (fixPage pages[i.toNat])) hi).size < 2 ^ 32 := by rw [Array.size_set]; exact hs
  have hi' : i.toNat < (pages.set i.toNat (f (fixPage pages[i.toNat])) hi).size := by rw [Array.size_set]; exact hi
  rw [modPage_eq _ _ _ hs' hi', modPage_eq _ _ _ hs hi]
  simp only [Array.getElem_set_self, Array.set_set, Function.comp]
  have hX : (f (fixPage pages[i.toNat])).size = 4096 := hf _ (fixPage_size _)
  have : fixPage (f (fixPage pages[i.toNat])) = f (fixPage pages[i.toNat]) := by
    generalize f (fixPage pages[i.toNat]) = X at hX ⊢
    unfold fixPage; simp [hX]
  rw [this]

theorem pset_size' (p : ByteArray) (o : USize) (v : UInt8) (h : p.size = 4096) : (pset p o v).size = 4096 := by
  rw [pset_size]; exact h

theorem idx_add (a : UInt32) (k : Nat) (hk : a.toNat % 4096 + k < 4096) (hk32 : k < 4) :
    ((a + UInt32.ofNat k) >>> 12).toUSize = (a >>> 12).toUSize := by
  apply USize.toNat_inj.mp
  rw [idx_toNat, idx_toNat, UInt32.toNat_add, UInt32.toNat_ofNat']
  have := a.toNat_lt
  rw [Nat.mod_eq_of_lt (show k < 2 ^ 32 by omega)]
  rw [Nat.mod_eq_of_lt (show a.toNat + k < 2 ^ 32 by omega)]
  omega

theorem off_add (a : UInt32) (k : Nat) (hk : a.toNat % 4096 + k < 4096) (hk32 : k < 4) :
    ((a + UInt32.ofNat k) &&& 0xFFF).toUSize = (a &&& 0xFFF).toUSize + (OfNat.ofNat k : USize) := by
  apply USize.toNat_inj.mp
  rw [off_toNat, off_add_toNat a k hk, UInt32.toNat_add, UInt32.toNat_ofNat']
  have := a.toNat_lt
  rw [Nat.mod_eq_of_lt (show k < 2 ^ 32 by omega)]
  rw [Nat.mod_eq_of_lt (show a.toNat + k < 2 ^ 32 by omega)]
  omega

/-- A word store is four byte stores, in increasing address order. -/
theorem wr32_eq (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 4 = 0) (v : UInt32) :
    wr32 pages a v = wr8 (wr8 (wr8 (wr8 pages a v.toUInt8) (a + 1) (v >>> 8).toUInt8) (a + 2) (v >>> 16).toUInt8)
      (a + 3) (v >>> 24).toUInt8 := by
  have hlt := a.toNat_lt
  have hi := idx_lt pages hp a
  unfold wr8
  rw [show (a + 1) = a + UInt32.ofNat 1 from rfl, show (a + 2) = a + UInt32.ofNat 2 from rfl,
    show (a + 3) = a + UInt32.ofNat 3 from rfl,
    idx_add a 1 (by omega) (by omega), idx_add a 2 (by omega) (by omega), idx_add a 3 (by omega) (by omega),
    off_add a 1 (by omega) (by omega), off_add a 2 (by omega) (by omega), off_add a 3 (by omega) (by omega)]
  rw [modPage_comp pages hp _ hi _ _ (fun p hp => pset_size' p _ _ hp)]
  rw [modPage_comp pages hp _ hi _ _ (fun p hp => by simp only [Function.comp]; exact pset_size' _ _ _ (pset_size' p _ _ hp))]
  rw [modPage_comp pages hp _ hi _ _ (fun p hp => by
    simp only [Function.comp]; exact pset_size' _ _ _ (pset_size' _ _ _ (pset_size' p _ _ hp)))]
  unfold wr32
  rfl

/-- A half-word store is two byte stores. -/
theorem wr16_eq (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 2 = 0) (v : UInt32) :
    wr16 pages a v = wr8 (wr8 pages a v.toUInt8) (a + 1) (v >>> 8).toUInt8 := by
  have hlt := a.toNat_lt
  have hi := idx_lt pages hp a
  unfold wr8
  rw [show (a + 1) = a + UInt32.ofNat 1 from rfl, idx_add a 1 (by omega) (by omega), off_add a 1 (by omega) (by omega)]
  rw [modPage_comp pages hp _ hi _ _ (fun p hp => pset_size' p _ _ hp)]
  unfold wr16
  rfl

theorem extract_extract {n : Nat} (v : BitVec n) (s m t k : Nat) (h : t + k ≤ m) :
    (v.extractLsb' s m).extractLsb' t k = v.extractLsb' (s + t) k := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_extractLsb', hi, decide_true, Bool.true_and, show t + i < m by omega, Nat.add_assoc]

theorem byte_of (v : UInt32) (k : Nat) (hk : k < 4) :
    ((v >>> UInt32.ofNat (8 * k)).toUInt8).toBitVec = v.toBitVec.extractLsb' (8 * k) 8 := by
  apply BitVec.eq_of_toNat_eq
  rw [UInt8.toNat_toBitVec, UInt32.toNat_toUInt8, UInt32.toNat_shiftRight, BitVec.extractLsb'_toNat,
    UInt32.toNat_toBitVec, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (show 8 * k < 2 ^ 32 by omega),
    Nat.mod_eq_of_lt (show 8 * k < 32 by omega)]

/-- `writeBytes` of a word, byte by byte. -/
theorem writeBytes_four (mem : LIFT.Mem) (a : Nat) (v : BitVec 32) :
    writeBytes mem a 4 v = (((mem.write a (v.extractLsb' 0 8)).write (a + 1) (v.extractLsb' 8 8)).write (a + 2)
      (v.extractLsb' 16 8)).write (a + 3) (v.extractLsb' 24 8) := by
  simp only [writeBytes]
  rw [extract_extract _ _ _ _ _ (by decide), extract_extract _ _ _ _ _ (by decide),
    extract_extract _ _ _ _ _ (by decide), extract_extract _ _ _ _ _ (by decide),
    extract_extract _ _ _ _ _ (by decide), extract_extract _ _ _ _ _ (by decide)]

theorem writeBytes_two (mem : LIFT.Mem) (a : Nat) (v : BitVec 16) :
    writeBytes mem a 2 v = (mem.write a (v.extractLsb' 0 8)).write (a + 1) (v.extractLsb' 8 8) := by
  simp only [writeBytes]
  rw [extract_extract _ _ _ _ _ (by decide)]

theorem writeBytes_one (mem : LIFT.Mem) (a : Nat) (v : BitVec 8) :
    writeBytes mem a 1 v = mem.write a (v.extractLsb' 0 8) := rfl

/-- A store the fast path makes: aligned, in RAM, outside the HTIF window. -/
theorem vmem_write_ram (m : M) (h : Inv m) (rs : UInt32) (hrs : rs.toNat < 32) (off : BitVec 32) (width : Nat)
    (ea : UInt32) (hea : (rget m.x rs).toBitVec + off = ea.toBitVec) (hal : ea.toNat % width = 0)
    (hw : width = 1 ∨ width = 2 ∨ width = 4) (hge : 0x80000000 ≤ ea.toNat) (hok : hOK m.k ea = true)
    (d : BitVec (8 * width)) :
    vmem_write (preExec m) (rs.toBitVec.setWidth 5) off width d .Write =
      (.Ok true, write_ram (preExec m) (ea.toBitVec.zeroExtend 34) width d) := by
  have hlt := ea.toNat_lt
  have hw4 : width ≤ 4 := by rcases hw with rfl | rfl | rfl <;> omega
  have hend : ea.toNat + width ≤ 2 ^ 32 := by rcases hw with rfl | rfl | rfl <;> omega
  unfold vmem_write ext_data_get_addr
  rw [rX_bits_view _ m.x h.xsize h.x0 rfl rs hrs, hea]
  have hmis : check_misaligned ea.toBitVec width = false := by
    unfold check_misaligned plat_enable_misaligned_access is_aligned_vaddr
    simp [hal]
  simp only [hmis, Bool.false_eq_true, ↓reduceIte]
  unfold vmem_write_addr
  rw [translateAddr_eq]
  simp only
  rw [mem_write_ram m h ea width hw4 hge hend hok d (preExec m) rfl rfl]
  rfl

theorem execute_STORE_eq (m : Machine) (imm : BitVec 12) (rs2 rs1 : regidx) (width : Nat) :
    execute m (.STORE imm rs2 rs1 width) =
      match vmem_write m rs1 (imm.signExtend 32) width
          (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write with
      | (.Ok _, m') => (RETIRE_SUCCESS, m')
      | (.Err e, m') => (e, m') := by
  rw [execute_eq_hand]; rfl

/-- A store on the fast path, whose pages after equal `writeBytes` of the stored value. -/
theorem store_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (width : Nat) (hw : width = 1 ∨ width = 2 ∨ width = 4) (hop : opOf (rd32 m.pages m.pc) = 0x23)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .STORE ((rd32 m.pages m.pc).toBitVec.extractLsb 31 25 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 11 7)
        ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) width)
    (hal : (rget m.x (rs1Of (rd32 m.pages m.pc)) + immS (rd32 m.pages m.pc)).toNat % width = 0)
    (hge : 0x80000000 ≤ (rget m.x (rs1Of (rd32 m.pages m.pc)) + immS (rd32 m.pages m.pc)).toNat)
    (hok : hOK m.k (rget m.x (rs1Of (rd32 m.pages m.pc)) + immS (rd32 m.pages m.pc)) = true)
    (pages' : Pages) (hp' : PagesOK pages')
    (hmem : writeBytes (viewMem m.pages) (rget m.x (rs1Of (rd32 m.pages m.pc)) + immS (rd32 m.pages m.pc)).toNat width
      (((rget m.x (rs2Of (rd32 m.pages m.pc))).toBitVec.extractLsb (width * 8 - 1) 0).setWidth (8 * width)) =
      viewMem pages') :
    RSpec m (fin (m.pc + 4) m.x pages' m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec (m.pc + 4) m.x pages' h.xsize h.x0 hp'
  rw [execute_STORE_eq, rX_bits_view _ m.x h.xsize h.x0 rfl _ (rs2Of_lt _),
    vmem_write_ram m h _ (rs1Of_lt _) _ width _ (by rw [← immS_eq, UInt32.toBitVec_add]) hal hw hge hok]
  simp only
  unfold write_ram
  rw [zext34_toNat]
  rw [show (preExec m).mem = viewMem m.pages from rfl, hmem]
  simp only [afterExec, preExec, set_next_pc, view, pc4_toBitVec]

theorem add_toNat (a : UInt32) (k : Nat) (hk : a.toNat + k < 2 ^ 32) : (a + UInt32.ofNat k).toNat = a.toNat + k := by
  rw [UInt32.toNat_add, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (show k < 2 ^ 32 by omega), Nat.mod_eq_of_lt hk]

theorem byte0 (v : UInt32) : v.toUInt8.toBitVec = v.toBitVec.extractLsb' 0 8 := by
  have := byte_of v 0 (by decide); simpa using this
theorem byte1 (v : UInt32) : ((v >>> 8).toUInt8).toBitVec = v.toBitVec.extractLsb' 8 8 := byte_of v 1 (by decide)
theorem byte2 (v : UInt32) : ((v >>> 16).toUInt8).toBitVec = v.toBitVec.extractLsb' 16 8 := byte_of v 2 (by decide)
theorem byte3 (v : UInt32) : ((v >>> 24).toUInt8).toBitVec = v.toBitVec.extractLsb' 24 8 := byte_of v 3 (by decide)

theorem pagesOK_wr32 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 4 = 0) (v : UInt32) :
    PagesOK (wr32 pages a v) := by
  rw [wr32_eq pages hp a ha v]
  exact pagesOK_wr8 _ (pagesOK_wr8 _ (pagesOK_wr8 _ (pagesOK_wr8 _ hp _ _) _ _) _ _) _ _

theorem viewMem_wr32 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 4 = 0) (v : UInt32) :
    viewMem (wr32 pages a v) = writeBytes (viewMem pages) a.toNat 4 v.toBitVec := by
  have hlt := a.toNat_lt
  have h1 := pagesOK_wr8 pages hp a v.toUInt8
  have h2 := pagesOK_wr8 _ h1 (a + 1) (v >>> 8).toUInt8
  have h3 := pagesOK_wr8 _ h2 (a + 2) (v >>> 16).toUInt8
  rw [wr32_eq pages hp a ha v, viewMem_wr8 _ h3, viewMem_wr8 _ h2, viewMem_wr8 _ h1, viewMem_wr8 _ hp,
    writeBytes_four, byte0, byte1, byte2, byte3,
    show (a + 1) = a + UInt32.ofNat 1 from rfl, show (a + 2) = a + UInt32.ofNat 2 from rfl,
    show (a + 3) = a + UInt32.ofNat 3 from rfl,
    add_toNat a 1 (by omega), add_toNat a 2 (by omega), add_toNat a 3 (by omega)]

theorem pagesOK_wr16 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 2 = 0) (v : UInt32) :
    PagesOK (wr16 pages a v) := by
  rw [wr16_eq pages hp a ha v]
  exact pagesOK_wr8 _ (pagesOK_wr8 _ hp _ _) _ _

theorem viewMem_wr16 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 2 = 0) (v : UInt32) :
    viewMem (wr16 pages a v) = writeBytes (viewMem pages) a.toNat 2 (v.toBitVec.setWidth 16) := by
  have hlt := a.toNat_lt
  have h1 := pagesOK_wr8 pages hp a v.toUInt8
  have e0 : (v.toBitVec.setWidth 16).extractLsb' 0 8 = v.toBitVec.extractLsb' 0 8 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    simp only [BitVec.getLsbD_extractLsb', BitVec.getLsbD_setWidth, hi, decide_true, Bool.true_and,
      show 0 + i < 16 by omega]
  have e1 : (v.toBitVec.setWidth 16).extractLsb' 8 8 = v.toBitVec.extractLsb' 8 8 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    simp only [BitVec.getLsbD_extractLsb', BitVec.getLsbD_setWidth, hi, decide_true, Bool.true_and,
      show 8 + i < 16 by omega]
  rw [wr16_eq pages hp a ha v, viewMem_wr8 _ h1, viewMem_wr8 _ hp, writeBytes_two, byte0, byte1, e0, e1,
    show (a + 1) = a + UInt32.ofNat 1 from rfl, add_toNat a 1 (by omega)]

end LIFTRVSail.Fast_Arch_Proof
