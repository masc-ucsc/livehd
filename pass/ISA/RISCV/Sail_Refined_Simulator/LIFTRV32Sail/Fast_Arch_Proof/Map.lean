/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: the memory map and the fetch

Sail's memory map on the accesses the fast path makes: in RAM (from 0x80000000), outside the CLINT,
and outside the HTIF window (`hOK`), a read is a plain RAM read and a write a plain RAM write.
`fetch_fast`: the fetch at a 4-aligned pc in RAM outside the HTIF window, of a word that is not
compressed, reads `rd32`.
-/
import LIFTRV32Sail.Fast_Arch_Proof.Guards
import LIFTRV32Sail.Fast_Arch_Proof.Bytes
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine LIFTRV RV32_Arch_Model

theorem zext34_toNat (a : UInt32) : (a.toBitVec.zeroExtend 34).toNat = a.toNat := by
  simp [BitVec.toNat_setWidth]; have := a.toNat_lt; omega

theorem htif_out' (m : M) (h : Inv m) (a0 a : UInt32) (hok : hOK m.k a0 = true) (n : Nat)
    (h1 : a0.toNat ≤ a.toNat) (hn : a.toNat + n ≤ a0.toNat + 4) :
    within_htif_writable (view m).1 (a.toBitVec.zeroExtend 34) n = false := by
  have hb := h.hb
  unfold within_htif_writable
  simp only [view]
  unfold hOK at hok
  have hlt := a.toNat_lt
  cases ht : m.k.htif.tohost_base with
  | none => rfl
  | some base =>
    rw [ht] at hb
    simp only [hBounds, Prod.mk.injEq] at hb
    obtain ⟨hlo, hhi⟩ := hb
    rw [hlo, hhi] at hok
    have hbase := base.isLt
    have hb8 := (base + 8#34).isLt
    simp only [Bool.or_eq_true, decide_eq_true_eq, UInt64.lt_iff_toNat_lt, UInt64.le_iff_toNat_le,
      UInt64.toNat_add, UInt32.toNat_toUInt64, Nat.toUInt64_eq, UInt64.toNat_ofNat'] at hok
    have e1 : base.toNat % 2 ^ 64 = base.toNat := Nat.mod_eq_of_lt (by omega)
    have e2 : (base + 8#34).toNat % 2 ^ 64 = (base + 8#34).toNat := Nat.mod_eq_of_lt (by omega)
    have hlt0 := a0.toNat_lt
    have e3 : (a0.toNat + (4 : UInt64).toNat) % 2 ^ 64 = a0.toNat + 4 := by
      have : (4 : UInt64).toNat = 4 := rfl
      rw [this]; exact Nat.mod_eq_of_lt (by omega)
    rw [e1, e2, e3] at hok
    have hp : (a.toBitVec.zeroExtend 34 + BitVec.ofNat 34 n).toNat = a.toNat + n := by
      rw [BitVec.toNat_add, zext34_toNat, BitVec.toNat_ofNat]
      rw [Nat.mod_eq_of_lt (show n < 2 ^ 34 by omega)]; exact Nat.mod_eq_of_lt (by omega)
    have hg : (base + BitVec.ofNat 34 htif_tohost_size).toNat = (base + 8#34).toNat := rfl
    simp only [Bool.and_eq_false_imp, decide_eq_true_eq, decide_eq_false_iff_not, Nat.not_le]
    rw [hg, hp, zext34_toNat]
    intro h2
    rcases hok with hok | hok
    · omega
    · omega

theorem htif_out (m : M) (h : Inv m) (a : UInt32) (hok : hOK m.k a = true) (n : Nat) (hn : n ≤ 4) :
    within_htif_writable (view m).1 (a.toBitVec.zeroExtend 34) n = false :=
  htif_out' m h a a hok n (Nat.le_refl _) (by omega)

theorem clint_out (a : UInt32) (ha : 0x80000000 ≤ a.toNat) (n : Nat) :
    within_clint Platform.lift (a.toBitVec.zeroExtend 34) n = false := by
  unfold within_clint Platform.lift plat_clint_base
  simp only [zext34_toNat, Bool.and_eq_false_imp, decide_eq_true_eq, decide_eq_false_iff_not]
  intro _; have : (0x2000000#34 : BitVec 34).toNat = 0x2000000 := rfl
  have h2 : (786432#34 : BitVec 34).toNat = 786432 := rfl
  rw [this, h2]; omega

theorem phys_in (a : UInt32) (ha : 0x80000000 ≤ a.toNat) (n : Nat) (han : a.toNat + n ≤ 2 ^ 32) :
    within_phys_mem Platform.lift (a.toBitVec.zeroExtend 34) n = true := by
  unfold within_phys_mem Platform.lift
  simp only [zext34_toNat, Bool.or_eq_true, Bool.and_eq_true, decide_eq_true_eq]
  have h1 : (2147483648#34 : BitVec 34).toNat = 2147483648 := rfl
  rw [h1]; left; omega

/-- A read of `n` bytes (1 to 4) in RAM, outside the HTIF window, is a plain RAM read. -/
theorem mem_read_ram (m : M) (h : Inv m) (a0 a : UInt32) (n : Nat) (h1 : a0.toNat ≤ a.toNat)
    (hn : a.toNat + n ≤ a0.toNat + 4) (ha : 0x80000000 ≤ a.toNat)
    (han : a.toNat + n ≤ 2 ^ 32) (hok : hOK m.k a0 = true) (t : AccessType) :
    mem_read (view m).1 t (a.toBitVec.zeroExtend 34) n = .Ok (readBytes (viewMem m.pages) n a.toNat) := by
  unfold mem_read checked_mem_read within_mmio_readable within_htif_readable
  rw [show (view m).1.plat = Platform.lift from rfl, clint_out a ha, htif_out' m h a0 a hok n h1 hn, phys_in a ha n han]
  simp only [Bool.false_and, Bool.or_self, Bool.false_eq_true, ↓reduceIte]
  unfold phys_mem_read read_ram
  rw [zext34_toNat]; rfl

/-- A write of `n` bytes (1 to 4) in RAM, outside the HTIF window, is a plain RAM write. -/
theorem mem_write_ram (m : M) (h : Inv m) (a : UInt32) (n : Nat) (hn : n ≤ 4) (ha : 0x80000000 ≤ a.toNat)
    (han : a.toNat + n ≤ 2 ^ 32) (hok : hOK m.k a = true) (d : BitVec (8 * n)) (a0 : Machine)
    (ha0 : a0.htif = (view m).1.htif) (ha0p : a0.plat = Platform.lift) :
    mem_write_value a0 (a.toBitVec.zeroExtend 34) n d = (.Ok true, write_ram a0 (a.toBitVec.zeroExtend 34) n d) := by
  unfold mem_write_value checked_mem_write within_mmio_writable
  have e : within_htif_writable a0 (a.toBitVec.zeroExtend 34) n = within_htif_writable (view m).1 (a.toBitVec.zeroExtend 34) n := by
    unfold within_htif_writable; rw [ha0]
  rw [ha0p, clint_out a ha, e, htif_out m h a hok n hn, phys_in a ha n han]
  simp

theorem getLsbD_append_lo {n m : Nat} (x : BitVec n) (y : BitVec m) (i : Nat) (h : i < m) :
    (x ++ y).getLsbD i = y.getLsbD i := by
  rw [BitVec.getLsbD_append]; simp [h]

theorem access_of {w : Nat} (x : BitVec w) (i : Nat) (hi : i < w) : access x i = BitVec.ofBool (x.getLsbD i) := by
  unfold access; simp [hi]

theorem low_bits (a : UInt32) (h : a &&& 3 = 0) : a.toBitVec.getLsbD 0 = false ∧ a.toBitVec.getLsbD 1 = false := by
  have h' := congrArg (fun y : UInt32 => y.toBitVec) h
  simp only [UInt32.toBitVec_and] at h'
  have e : (3 : UInt32).toBitVec = 3#32 := rfl
  rw [e] at h'
  constructor
  · have := congrArg (·.getLsbD 0) h'; simpa using this
  · have := congrArg (·.getLsbD 1) h'; simpa using this

theorem ramOK_parts (k : K) (a mask : UInt32) (h : ramOK k a mask = true) :
    a &&& mask = 0 ∧ 0x80000000 ≤ a.toNat ∧ hOK k a = true := by
  unfold ramOK at h
  simp only [Bool.and_eq_true, beq_iff_eq, decide_eq_true_eq] at h
  obtain ⟨⟨h1, h2⟩, h3⟩ := h
  exact ⟨h1, by have := UInt32.le_iff_toNat_le.mp h2; simpa using this, h3⟩

theorem and3_mod4 (a : UInt32) (h : a &&& 3 = 0) : a.toNat % 4 = 0 := by
  have := congrArg UInt32.toNat h
  rw [UInt32.toNat_and] at this
  have e : (3 : UInt32).toNat = 2 ^ 2 - 1 := rfl
  rw [e, Nat.and_two_pow_sub_one_eq_mod] at this
  exact this

/-- The fetch at a 4-aligned pc in RAM, outside the HTIF window, of a word that is not compressed. -/
theorem fetch_fast (m : M) (h : Inv m) (hpc : ramOK m.k m.pc 3 = true) (hw : rd32 m.pages m.pc &&& 3 = 3) :
    fetch (view m).1 = .F_Base (rd32 m.pages m.pc).toBitVec := by
  obtain ⟨h3, hge, hok⟩ := ramOK_parts _ _ _ hpc
  obtain ⟨b0, b1⟩ := low_bits _ h3
  have h4 := and3_mod4 _ h3
  have hlt := m.pc.toNat_lt
  have hpc4 : m.pc.toNat + 4 ≤ 2 ^ 32 := by omega
  unfold fetch
  simp only [view]
  have ac0 : access m.pc.toBitVec 0 = 0#1 := by rw [access_of _ _ (by decide), b0]; rfl
  have ac1 : access m.pc.toBitVec 1 = 0#1 := by rw [access_of _ _ (by decide), b1]; rfl
  simp only [ac0, ac1, bne_self_eq_false, Bool.false_and, Bool.or_self, Bool.false_eq_true,
    ↓reduceIte, translateAddr_eq]
  have r1 := mem_read_ram m h m.pc m.pc 2 (Nat.le_refl _) (by omega) hge (by omega) hok .InstructionFetch
  simp only [view] at r1
  rw [r1]
  simp only
  have hv := rd32_view m.pages h.pages m.pc h4
  -- the low parcel is not compressed
  have hlow : (viewMem m.pages m.pc.toNat).getLsbD 0 = true ∧ (viewMem m.pages m.pc.toNat).getLsbD 1 = true := by
    have e := congrArg UInt32.toBitVec hw
    rw [UInt32.toBitVec_and, hv] at e
    have e3 : (3 : UInt32).toBitVec = 3#32 := rfl
    rw [e3] at e
    have e0 := congrArg (·.getLsbD 0) e
    have e1 := congrArg (·.getLsbD 1) e
    simp only [BitVec.getLsbD_and] at e0 e1
    rw [getLsbD_append_lo _ _ _ (by decide), getLsbD_append_lo _ _ _ (by decide)] at e0 e1
    have c0 : (3#32).getLsbD 0 = true := by decide
    have c1 : (3#32).getLsbD 1 = true := by decide
    rw [c0, Bool.and_true] at e0
    rw [c1, Bool.and_true] at e1
    exact ⟨by rw [e0], by rw [e1]⟩
  have hrvc : isRVC (readBytes (viewMem m.pages) 2 m.pc.toNat) = false := by
    unfold isRVC
    rw [readBytes_two]
    have : (viewMem m.pages (m.pc.toNat + 1) ++ viewMem m.pages m.pc.toNat).extractLsb 1 0 = 0b11#2 := by
      apply BitVec.eq_of_getLsbD_eq; intro i hi
      have : i = 0 ∨ i = 1 := by omega
      rcases this with rfl | rfl
      · rw [BitVec.getLsbD_extractLsb, getLsbD_append_lo _ _ _ (by decide), hlow.1]; decide
      · rw [BitVec.getLsbD_extractLsb, getLsbD_append_lo _ _ _ (by decide), hlow.2]; decide
    rw [this]; rfl
  rw [hrvc]
  simp only [Bool.false_eq_true, ↓reduceIte]
  have e2 : m.pc.toBitVec + 2#32 = (m.pc + 2).toBitVec := by rw [UInt32.toBitVec_add]; rfl
  have hpc2 : (m.pc + 2).toNat = m.pc.toNat + 2 := by
    rw [UInt32.toNat_add]; have : (2 : UInt32).toNat = 2 := rfl; rw [this]; omega
  have r2 := mem_read_ram m h m.pc (m.pc + 2) 2 (by omega) (by omega) (by omega) (by omega) hok .InstructionFetch
  simp only [view] at r2
  rw [e2, r2, hv, readBytes_two, readBytes_two, hpc2]

end LIFTRV32Sail.Fast_Arch_Proof
