/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: plain RAM reads

Sail's memory map on a read that `ramOK` admits (`Fast_Engine/Mem.lean`: aligned, in RAM `[0x80000000, 2^32)`, outside
the HTIF window; the CLINT and the ROM lie below RAM): `mem_read_ramA` (on any machine with the HTIF of the machine
the fast path's fields are read from) and `mem_read_ram` (on a state with the invariant) give `readBytes` of the
machine's memory. The translation's proofs use it for the PTEs the superpage's lookup reads (`Fast_Arch_Proof/Xlat.lean`);
`Fast_Arch_Proof/Map.lean` for the loads and stores.
-/
import LIFTRV64Sail.Fast_Arch_Proof.Slow
import LIFTRV64Sail.Fast_Arch_Proof.Bytes

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV RV64_Arch_Model LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-- What `ramOK` says, on numbers. -/
theorem ramOK_parts (hh : Hot) (pa mask : UInt64) (h : ramOK hh pa mask = true) :
    pa &&& mask = 0 ∧ 0x80000000 ≤ pa.toNat ∧ pa.toNat < 2 ^ 32 ∧
      (pa.toNat + 8 < hh.hlo.toNat ∨ hh.hhi.toNat ≤ pa.toNat) := by
  unfold ramOK at h
  simp only [Bool.and_eq_true, beq_iff_eq, decide_eq_true_eq, Bool.or_eq_true] at h
  obtain ⟨⟨⟨h1, h2⟩, h3⟩, h4⟩ := h
  have e2 := UInt64.le_iff_toNat_le.mp h2
  have e3 := UInt64.lt_iff_toNat_lt.mp h3
  refine ⟨h1, by simpa using e2, by simpa using e3, ?_⟩
  rcases h4 with h4 | h4
  · left
    have e4 := UInt64.lt_iff_toNat_lt.mp h4
    rw [UInt64.toNat_add, show (8 : UInt64).toNat = 8 from rfl, Nat.mod_eq_of_lt (by simp at e3; omega)] at e4
    exact e4
  · right; exact UInt64.le_iff_toNat_le.mp h4

/-- An access `[q, q + n)` inside `[pa0, pa0 + 8)`, where `ramOK` admits `pa0`, is outside the HTIF window (on any
machine with the HTIF of the machine the fields are read from). -/
theorem htif_outA (a0 a : Machine) (hhtif : a.htif = a0.htif) (pa0 mask : UInt64)
    (hr : ramOK (hotOf a0) pa0 mask = true) (q : BitVec 64) (n : Nat) (h1 : pa0.toNat ≤ q.toNat)
    (h2 : q.toNat + n ≤ pa0.toNat + 8) : within_htif_writable a q n = false := by
  obtain ⟨-, -, hlt, hw⟩ := ramOK_parts _ _ _ hr
  simp only [hotOf] at hw
  unfold within_htif_writable
  rw [hhtif]
  cases hb : a0.htif.tohost_base with
  | none => rfl
  | some b =>
    rw [hb] at hw
    simp only [hBounds, UInt64.toNat_ofBitVec] at hw
    have hq : (q + BitVec.ofNat 64 n).toNat = q.toNat + n := by
      rw [BitVec.toNat_add, BitVec.toNat_ofNat]
      have := q.isLt
      rw [Nat.mod_eq_of_lt (show n < 2 ^ 64 by omega)]; exact Nat.mod_eq_of_lt (by omega)
    rw [hq]
    simp only [Bool.and_eq_false_imp, decide_eq_true_eq, decide_eq_false_iff_not]
    intro hlt'
    rcases hw with hw | hw <;> omega

/-- `htif_outA` on a state with the invariant. -/
theorem htif_out (m : M) (h : Inv m) (a : Machine) (hhtif : a.htif = m.k.a.htif) (pa0 mask : UInt64)
    (hr : ramOK m.k.hot pa0 mask = true) (q : BitVec 64) (n : Nat) (h1 : pa0.toNat ≤ q.toNat)
    (h2 : q.toNat + n ≤ pa0.toNat + 8) : within_htif_writable a q n = false := by
  rw [h.hot] at hr; exact htif_outA m.k.a a hhtif pa0 mask hr q n h1 h2

theorem clint_out (q : BitVec 64) (hq : 0x80000000 ≤ q.toNat) (n : Nat) : within_clint q n = false := by
  unfold within_clint plat_clint_base plat_clint_size
  simp only [Bool.and_eq_false_imp, decide_eq_true_eq, decide_eq_false_iff_not]
  omega

theorem phys_in (q : BitVec 64) (hq : 0x80000000 ≤ q.toNat) (n : Nat) (hn : q.toNat + n ≤ 2 ^ 32) :
    within_phys_mem q n = true := by
  unfold within_phys_mem plat_ram_base plat_ram_size
  simp only [Bool.or_eq_true, Bool.and_eq_true, decide_eq_true_eq]
  left; omega

/-- **A read in RAM outside the HTIF window is a plain RAM read**: `[q, q + n)` inside `[pa0, pa0 + 8)` for an address
`pa0` that `ramOK` admits, and below 2^32. -/
theorem mem_read_ramA (a0 a : Machine) (hhtif : a.htif = a0.htif) (pa0 mask : UInt64)
    (hr : ramOK (hotOf a0) pa0 mask = true) (q : BitVec 64) (n : Nat) (h1 : pa0.toNat ≤ q.toNat)
    (h2 : q.toNat + n ≤ pa0.toNat + 8) (hend : q.toNat + n ≤ 2 ^ 32) (t : AccessType) :
    mem_read a t q n = .Ok (readBytes a.mem n q.toNat) := by
  obtain ⟨-, hge, -, -⟩ := ramOK_parts _ _ _ hr
  unfold mem_read checked_mem_read within_mmio_readable within_htif_readable
  rw [clint_out q (by omega), htif_outA a0 a hhtif pa0 mask hr q n h1 h2, phys_in q (by omega) n hend]
  rfl

/-- `mem_read_ramA` on a state with the invariant. -/
theorem mem_read_ram (m : M) (h : Inv m) (a : Machine) (hhtif : a.htif = m.k.a.htif) (pa0 mask : UInt64)
    (hr : ramOK m.k.hot pa0 mask = true) (q : BitVec 64) (n : Nat) (h1 : pa0.toNat ≤ q.toNat)
    (h2 : q.toNat + n ≤ pa0.toNat + 8) (hend : q.toNat + n ≤ 2 ^ 32) (t : AccessType) :
    mem_read a t q n = .Ok (readBytes a.mem n q.toNat) := by
  rw [h.hot] at hr; exact mem_read_ramA m.k.a a hhtif pa0 mask hr q n h1 h2 hend t

/-- The alignment `ramOK` checks, on numbers: `pa &&& (n - 1) = 0` for `n` = 1, 2, 4, 8. -/
theorem and_mask_mod (pa : UInt64) (k : Nat) (hk : k ≤ 3) (h : pa &&& UInt64.ofNat (2 ^ k - 1) = 0) :
    pa.toNat % 2 ^ k = 0 := by
  have := congrArg UInt64.toNat h
  rw [UInt64.toNat_and, UInt64.toNat_ofNat', Nat.mod_eq_of_lt (by
    have : 2 ^ k ≤ 8 := Nat.pow_le_pow_right (by decide) hk
    omega), Nat.and_two_pow_sub_one_eq_mod] at this
  exact this

/-- The alignment and the bounds of an aligned access that `ramOK` admits: `n` = 1, 2, 4 or 8 bytes, `mask = n - 1`;
`pa.toUInt32` (the pages' index) is `pa`. -/
theorem ramOK_al (hh : Hot) (pa mask : UInt64) (n : Nat)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (hr : ramOK hh pa mask = true) :
    pa.toNat % n = 0 ∧ pa.toNat + n ≤ 2 ^ 32 ∧ pa.toUInt32.toNat = pa.toNat := by
  obtain ⟨hal, hge, hlt, -⟩ := ramOK_parts _ _ _ hr
  have h32 : pa.toUInt32.toNat = pa.toNat := by rw [UInt64.toNat_toUInt32]; exact Nat.mod_eq_of_lt hlt
  rcases hw with ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩
  · exact ⟨Nat.mod_one _, by omega, h32⟩
  · have := and_mask_mod pa 1 (by omega) hal; exact ⟨this, by omega, h32⟩
  · have := and_mask_mod pa 2 (by omega) hal; exact ⟨this, by omega, h32⟩
  · have := and_mask_mod pa 3 (by omega) hal; exact ⟨this, by omega, h32⟩

end LIFTRV64Sail.Fast_Arch_Proof
