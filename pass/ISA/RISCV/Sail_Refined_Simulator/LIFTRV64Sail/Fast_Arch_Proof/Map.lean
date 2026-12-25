/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the memory map and the fetch

Sail's memory map on the accesses the fast path makes. `ramOK` admits a physical address `pa` when it is aligned, in
RAM (`[0x80000000, 2^32)`) and outside the HTIF window (`pa + 8` below `tohost`, or `pa` at or above `tohost + 8`,
the bounds of Sail's `within_htif_writable`); the CLINT and the ROM lie below RAM. Then:
- `mem_read_ram`, `mem_write_ram`: an access `[q, q + n)` inside `[pa, pa + 8)` and below 2^32 is a plain RAM read
  (`readBytes` of the memory) and a plain RAM write (`write_ram`), on any machine with the state's HTIF;
- `ramOK_al`, `ramOK_read`, `ramOK_write`: the aligned access of `n` = 1, 2, 4 or 8 bytes at `pa` that `ramOK`
  admits (with the mask `n - 1`): its alignment, its end below 2^32, `pa.toUInt32` (the pages' index) is `pa`, and
  the read and the write above;
- `archRdMem_fast`, `archWrMem_fast`: a load's and a store's access through `RV64_Arch_Model`'s interface
  (`ISem.archRdMem`, `ISem.archWrMem`: translation, then the memory map) at `xlR`'s or `xlW`'s address;
- `fetch_fast`: **the fetch on the fast path**: at a 4-aligned pc whose fetch translation is a plain RAM address
  (`ramOK` with mask 3), of a word whose low two bits are 0b11, `RV64_Arch_Model`'s fetch gives `rd32` at the physical pc
  and leaves the machine unchanged (both parcels translate without a TLB fill: `xlF_trans`, `xlF_trans2`).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Xlat
import LIFTRV64Sail.Fast_Arch_Proof.Bytes
import LIFTRV64Sail.Fast_Arch_Proof.Guards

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

/-- An access `[q, q + n)` inside `[pa0, pa0 + 8)`, where `ramOK` admits `pa0`, is outside the HTIF window. -/
theorem htif_out (m : M) (h : Inv m) (a : Machine) (hhtif : a.htif = m.k.a.htif) (pa0 mask : UInt64)
    (hr : ramOK m.k.hot pa0 mask = true) (q : BitVec 64) (n : Nat) (h1 : pa0.toNat ≤ q.toNat)
    (h2 : q.toNat + n ≤ pa0.toNat + 8) : within_htif_writable a q n = false := by
  obtain ⟨-, -, hlt, hw⟩ := ramOK_parts _ _ _ hr
  rw [h.hot] at hw
  simp only [hotOf] at hw
  unfold within_htif_writable
  rw [hhtif]
  cases hb : m.k.a.htif.tohost_base with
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
theorem mem_read_ram (m : M) (h : Inv m) (a : Machine) (hhtif : a.htif = m.k.a.htif) (pa0 mask : UInt64)
    (hr : ramOK m.k.hot pa0 mask = true) (q : BitVec 64) (n : Nat) (h1 : pa0.toNat ≤ q.toNat)
    (h2 : q.toNat + n ≤ pa0.toNat + 8) (hend : q.toNat + n ≤ 2 ^ 32) (t : AccessType) :
    mem_read a t q n = .Ok (readBytes a.mem n q.toNat) := by
  obtain ⟨-, hge, -, -⟩ := ramOK_parts _ _ _ hr
  unfold mem_read checked_mem_read within_mmio_readable within_htif_readable
  rw [clint_out q (by omega), htif_out m h a hhtif pa0 mask hr q n h1 h2, phys_in q (by omega) n hend]
  rfl

/-- **A write in RAM outside the HTIF window is a plain RAM write.** -/
theorem mem_write_ram (m : M) (h : Inv m) (a : Machine) (hhtif : a.htif = m.k.a.htif) (pa0 mask : UInt64)
    (hr : ramOK m.k.hot pa0 mask = true) (q : BitVec 64) (n : Nat) (h1 : pa0.toNat ≤ q.toNat)
    (h2 : q.toNat + n ≤ pa0.toNat + 8) (hend : q.toNat + n ≤ 2 ^ 32) (d : BitVec (8 * n)) :
    mem_write_value a q n d = (.Ok true, write_ram a q n d) := by
  obtain ⟨-, hge, -, -⟩ := ramOK_parts _ _ _ hr
  unfold mem_write_value checked_mem_write within_mmio_writable
  rw [clint_out q (by omega), htif_out m h a hhtif pa0 mask hr q n h1 h2, phys_in q (by omega) n hend]
  rfl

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

/-- **An aligned read that `ramOK` admits** is a plain RAM read, on any machine with the state's HTIF. -/
theorem ramOK_read (m : M) (h : Inv m) (a : Machine) (hhtif : a.htif = m.k.a.htif) (pa mask : UInt64) (n : Nat)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (hr : ramOK m.k.hot pa mask = true) (t : AccessType) :
    mem_read a t pa.toBitVec n = .Ok (readBytes a.mem n pa.toNat) := by
  obtain ⟨-, hend, -⟩ := ramOK_al _ _ _ n hw hr
  have hn : n ≤ 8 := by rcases hw with ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ <;> omega
  have := mem_read_ram m h a hhtif pa mask hr pa.toBitVec n (by simp) (by rw [UInt64.toNat_toBitVec]; omega)
    (by rw [UInt64.toNat_toBitVec]; omega) t
  rw [UInt64.toNat_toBitVec] at this; exact this

/-- **An aligned write that `ramOK` admits** is a plain RAM write, on any machine with the state's HTIF. -/
theorem ramOK_write (m : M) (h : Inv m) (a : Machine) (hhtif : a.htif = m.k.a.htif) (pa mask : UInt64) (n : Nat)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (hr : ramOK m.k.hot pa mask = true) (d : BitVec (8 * n)) :
    mem_write_value a pa.toBitVec n d = (.Ok true, write_ram a pa.toBitVec n d) := by
  obtain ⟨-, hend, -⟩ := ramOK_al _ _ _ n hw hr
  have hn : n ≤ 8 := by rcases hw with ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ <;> omega
  exact mem_write_ram m h a hhtif pa mask hr pa.toBitVec n (by simp) (by rw [UInt64.toNat_toBitVec]; omega)
    (by rw [UInt64.toNat_toBitVec]; omega) d

/-- **A load on the fast path, through `RV64_Arch_Model`'s interface** (`ISem.archRdMem`: the translation for a read, then
the memory map): `xlR`'s address, admitted by `ramOK`, is read as plain RAM. -/
theorem archRdMem_fast (m : M) (h : Inv m) (a : Machine) (hs : SameXl m.k.a a) (hhtif : a.htif = m.k.a.htif)
    (va mask : UInt64) (n : Nat)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (hr : ramOK m.k.hot (xlR m.k.hot va) mask = true) :
    ISem.archRdMem a n va.toBitVec = .ok (readBytes a.mem n (xlR m.k.hot va).toNat) := by
  unfold ISem.archRdMem
  rw [xlatPA_R m h a hs va (ramOK_ne _ _ _ hr)]
  simp only []
  rw [ramOK_read m h a hhtif _ mask n hw hr]

/-- **A store on the fast path, through `RV64_Arch_Model`'s interface** (`ISem.archWrMem`: the translation for a write,
then the memory map): `xlW`'s address, admitted by `ramOK`, is written as plain RAM, with no TLB fill. -/
theorem archWrMem_fast (m : M) (h : Inv m) (a : Machine) (hs : SameXl m.k.a a) (hhtif : a.htif = m.k.a.htif)
    (va mask : UInt64) (n : Nat)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (hr : ramOK m.k.hot (xlW m.k.hot va) mask = true) (d : BitVec (8 * n)) :
    ISem.archWrMem a n va.toBitVec d = (none, write_ram a (xlW m.k.hot va).toBitVec n d) := by
  have hn0 : (n == 0) = false := by
    rcases hw with ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ <;> rfl
  unfold ISem.archWrMem
  rw [xlW_trans m h a hs va (ramOK_ne _ _ _ hr)]
  simp only [hn0, Bool.false_eq_true, ite_false]
  rw [ramOK_write m h a hhtif _ mask n hw hr]

theorem low_bits64 (pc : UInt64) (h : pc &&& 3 = 0) :
    access pc.toBitVec 0 = 0#1 ∧ access pc.toBitVec 1 = 0#1 := by
  have h' := congrArg UInt64.toBitVec h
  simp only [UInt64.toBitVec_and] at h'
  have e : (3 : UInt64).toBitVec = 3#64 := rfl
  rw [e] at h'
  have b0 := congrArg (·.getLsbD 0) h'
  have b1 := congrArg (·.getLsbD 1) h'
  simp at b0 b1
  unfold access
  simp [b0, b1]

theorem word_low (w : UInt32) (hw : w &&& 3 = 3) : w.toBitVec.getLsbD 0 = true ∧ w.toBitVec.getLsbD 1 = true := by
  have h' := congrArg UInt32.toBitVec hw
  simp only [UInt32.toBitVec_and] at h'
  have e : (3 : UInt32).toBitVec = 3#32 := rfl
  rw [e] at h'
  have b0 := congrArg (·.getLsbD 0) h'
  have b1 := congrArg (·.getLsbD 1) h'
  simp at b0 b1
  exact ⟨b0, b1⟩

/-- **The fetch on the fast path**: at a 4-aligned pc whose fetch translation (Bare, or a hit of the software TLB) is
a plain RAM address, of a word whose low two bits are 0b11 (not compressed), `RV64_Arch_Model`'s fetch gives that word
(`rd32` at the physical pc) and leaves the machine unchanged. -/
theorem fetch_fast (m : M) (h : Inv m) (hal : m.pc &&& 3 = 0) (hpc : ramOK m.k.hot (xlF m.k.hot m.pc) 3 = true)
    (hlow : rd32 m.pages (xlF m.k.hot m.pc).toUInt32 &&& 3 = 3) :
    fetch (view m).1 = (.F_Base (rd32 m.pages (xlF m.k.hot m.pc).toUInt32).toBitVec, (view m).1) := by
  have hne := ramOK_ne _ _ _ hpc
  generalize hppc : xlF m.k.hot m.pc = ppc at hpc hlow hne
  obtain ⟨hal3, hge, hlt, -⟩ := ramOK_parts _ _ _ hpc
  have h4 := and3_mod4_64 ppc hal3
  have h32 : ppc.toUInt32.toNat = ppc.toNat := by rw [UInt64.toNat_toUInt32]; exact Nat.mod_eq_of_lt hlt
  obtain ⟨b0, b1⟩ := low_bits64 m.pc hal
  have b0' : access (view m).1.pc 0 = 0#1 := b0
  have b1' : access (view m).1.pc 1 = 0#1 := b1
  have ht1 : translateAddr (view m).1 (view m).1.pc .InstructionFetch = (.Ok ppc.toBitVec, (view m).1) := by
    have := xlF_trans m h (view m).1 (sameXl_view m) m.pc (by rw [hppc]; exact hne)
    rw [hppc] at this; exact this
  have ht2 : translateAddr (view m).1 ((view m).1.pc + 2#64) .InstructionFetch =
      (.Ok (ppc + 2).toBitVec, (view m).1) := by
    have := xlF_trans2 m h (view m).1 (sameXl_view m) m.pc hal (by rw [hppc]; exact hpc)
    rw [hppc, UInt64.toBitVec_add] at this; exact this
  have hr1 := mem_read_ram m h (view m).1 rfl ppc 3 hpc ppc.toBitVec 2 (by simp)
    (by rw [UInt64.toNat_toBitVec]; omega) (by rw [UInt64.toNat_toBitVec]; omega) .InstructionFetch
  rw [UInt64.toNat_toBitVec] at hr1
  have hp2 : (ppc + 2).toBitVec.toNat = ppc.toNat + 2 := by
    rw [UInt64.toBitVec_add, BitVec.toNat_add]; simp; omega
  have hr2 := mem_read_ram m h (view m).1 rfl ppc 3 hpc (ppc + 2).toBitVec 2 (by rw [hp2]; omega)
    (by rw [hp2]; omega) (by rw [hp2]; omega) .InstructionFetch
  have hv := rd32_view m.pages h.pages m.k.a.mem ppc.toUInt32 (by rw [h32]; exact h4)
  rw [h32, readBytes_two_two] at hv
  have hrvc : isRVC (readBytes (view m).1.mem 2 ppc.toNat) = false := by
    obtain ⟨w0, w1⟩ := word_low _ hlow
    rw [hv] at w0 w1
    unfold isRVC
    have hm : (view m).1.mem = viewMem64 m.pages m.k.a.mem := rfl
    rw [hm]
    have e : (readBytes (viewMem64 m.pages m.k.a.mem) 2 ppc.toNat).extractLsb 1 0 = 0b11#2 := by
      apply BitVec.eq_of_getLsbD_eq; intro i hi
      have : i = 0 ∨ i = 1 := by omega
      rcases this with rfl | rfl
      · simp only [BitVec.getLsbD_append, show (0 : Nat) < 16 by omega, ite_true] at w0
        simp only [BitVec.getLsbD_extractLsb, Nat.add_zero, w0]; decide
      · simp only [BitVec.getLsbD_append, show (1 : Nat) < 16 by omega, ite_true] at w1
        simp only [BitVec.getLsbD_extractLsb, Nat.zero_add, w1]; decide
    rw [e]; rfl
  unfold fetch
  simp only [b0', b1', bne_self_eq_false, Bool.false_and, Bool.or_self, Bool.false_eq_true, ite_false]
  rw [ht1]
  simp only []
  rw [hr1]
  simp only []
  rw [hrvc]
  simp only [Bool.false_eq_true, ite_false]
  rw [ht2]
  simp only []
  rw [hr2, hp2, hv]
  rfl

end LIFTRV64Sail.Fast_Arch_Proof
