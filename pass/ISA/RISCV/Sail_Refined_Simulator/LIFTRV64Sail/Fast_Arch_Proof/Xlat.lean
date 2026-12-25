/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: translation on the fast path

The fast path translates every fetch, load and store with `xlF`, `xlR`, `xlW` (`Fast_Engine/State.lean`): the address
itself when the access is not translated (the flags `bareF`, `bareD`), else a lookup of the software TLB
(`Fast_Engine/Tlb.lean`: its 4 KiB table, and on a tag miss its superpage), which gives 0 on a miss. This module proves
that **whenever the fast path's translation gives an address (not 0), it is `RV64_Arch_Model`'s translation, and the
machine is unchanged**: Sail's `translateAddr` gives the same physical address and fills nothing (`xlR_ok`, `xlW_ok`,
`xlF_ok`, and their forms on a state with the invariant, `xlR_trans`, `xlW_trans`, `xlF_trans`; the Bare cases alone:
`bareD_ok`, `bareF_ok`). The proof:
- a lookup that gives an address is a hit of the 4 KiB table or of the superpage (`look_cases`);
- a 4 KiB hit (`look_hit`): Sail's slot holds an entry the table keeps (`entOK`), its tag is the address's page number,
  and its permission bit is set; the tag's equality makes the address canonical for Sv39 (`canon_of_tag`), gives the
  entry's page number (`vpn_of_tag`) and Sail's slot (`hash_of_tag`); the permission bits are Sail's hit checks
  (`paOf_some`, `flags_and`); so Sail's lookup finds the entry and its hit path gives the entry's page with the
  address's offset, and the TLB is not touched (`translate_hit`);
- a superpage hit (`sp_trans`, the section "The superpage"): Sail's TLB hits the superpage's entry in slot 0, or walks
  the two PTEs `lookSP` read from the pages and puts the same entry back in slot 0.
The machine the translation runs on may be any machine that agrees with `K.a` on `mstatus`, `satp`, the privilege
and the TLB (`SameXl`), and whose memory is the pages the lookup read (`SameMem`: the superpage's walk reads them): the
view, or the machine an instruction's term runs on. Also: the TLB fill of such a translation changes nothing
(`xlatFill_R`, `xlatFill_W`), a fetch's second parcel (`pc + 2`, same page) translates to the first parcel's address
plus 2 (`xlF_add2`), and the block dispatch's translation without the superpage (`xlF4`), where it gives an address,
is `xlF`'s (`xlF_of_xlF4`).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Ram

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV RV64_Arch_Model LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

theorem u64_ext (X Y : UInt64) (h : ∀ i < 64, X.toBitVec.getLsbD i = Y.toBitVec.getLsbD i) : X = Y :=
  UInt64.toBitVec_inj.mp (BitVec.eq_of_getLsbD_eq h)

theorem ite1_bit (c : Bool) (i : Nat) (hi : i < 64) :
    (if c then (1 : UInt64) else 0).toBitVec.getLsbD i = (c && decide (i = 0)) := by
  have t : ∀ i < 64, (1 : UInt64).toBitVec.getLsbD i = decide (i = 0) := by decide
  cases c
  · simp
  · simp only [ite_true, Bool.true_and]; exact t i hi
theorem ite2_bit (c : Bool) (i : Nat) (hi : i < 64) :
    (if c then (2 : UInt64) else 0).toBitVec.getLsbD i = (c && decide (i = 1)) := by
  have t : ∀ i < 64, (2 : UInt64).toBitVec.getLsbD i = decide (i = 1) := by decide
  cases c
  · simp
  · simp only [ite_true, Bool.true_and]; exact t i hi
theorem ite4_bit (c : Bool) (i : Nat) (hi : i < 64) :
    (if c then (4 : UInt64) else 0).toBitVec.getLsbD i = (c && decide (i = 2)) := by
  have t : ∀ i < 64, (4 : UInt64).toBitVec.getLsbD i = decide (i = 2) := by decide
  cases c
  · simp
  · simp only [ite_true, Bool.true_and]; exact t i hi

theorem maskF_bit (i : Nat) (hi : i < 64) : (0xFFFFFFFFFFFFF000 : UInt64).toBitVec.getLsbD i = decide (12 ≤ i) := by
  have t : ∀ i < 64, (0xFFFFFFFFFFFFF000 : UInt64).toBitVec.getLsbD i = decide (12 ≤ i) := by decide
  exact t i hi

/-- The physical page base and its three permission bits, taken apart. -/
theorem flags_and (u : UInt64) (hu : ∀ i < 12, u.toBitVec.getLsbD i = false) (c1 c2 c4 : Bool) :
    ((u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& 0xFFFFFFFFFFFFF000 = u) ∧
    ((u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& 1 != 0) = c1 ∧
    ((u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& 2 != 0) = c2 ∧
    ((u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& 4 != 0) = c4 := by
  have hX : ∀ (m : UInt64), ∀ i < 64,
      ((u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& m).toBitVec.getLsbD i =
        ((u.toBitVec.getLsbD i || (c1 && decide (i = 0)) || (c2 && decide (i = 1)) || (c4 && decide (i = 2))) &&
          m.toBitVec.getLsbD i) := by
    intro m i hi
    simp only [UInt64.toBitVec_and, UInt64.toBitVec_or, BitVec.getLsbD_and, BitVec.getLsbD_or, ite1_bit c1 i hi,
      ite2_bit c2 i hi, ite4_bit c4 i hi]
  have t1 : ∀ i < 64, (1 : UInt64).toBitVec.getLsbD i = decide (i = 0) := by decide
  have t2 : ∀ i < 64, (2 : UInt64).toBitVec.getLsbD i = decide (i = 1) := by decide
  have t4 : ∀ i < 64, (4 : UInt64).toBitVec.getLsbD i = decide (i = 2) := by decide
  refine ⟨u64_ext _ _ fun i hi => ?_, ?_, ?_, ?_⟩
  · rw [hX _ i hi, maskF_bit i hi]
    by_cases h12 : i < 12
    · rw [hu i h12]; simp (disch := omega) only [dec_t, dec_f, Bool.and_false, Bool.false_and, Bool.false_or,
        Bool.or_false]
    · simp (disch := omega) only [dec_t, dec_f, Bool.and_false, Bool.false_and, Bool.false_or, Bool.or_false,
        Bool.and_true]
  · have e : (u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& 1 =
        (if c1 then 1 else 0) := u64_ext _ _ fun i hi => by
      rw [hX _ i hi, t1 i hi, ite1_bit c1 i hi]
      by_cases h0 : i = 0
      · subst h0; rw [hu 0 (by omega)]; cases c1 <;> simp
      · simp only [h0, decide_false, Bool.and_false]
    rw [e]; cases c1 <;> rfl
  · have e : (u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& 2 =
        (if c2 then 2 else 0) := u64_ext _ _ fun i hi => by
      rw [hX _ i hi, t2 i hi, ite2_bit c2 i hi]
      by_cases h0 : i = 1
      · subst h0; rw [hu 1 (by omega)]; cases c2 <;> simp
      · simp only [h0, decide_false, Bool.and_false]
    rw [e]; cases c2 <;> rfl
  · have e : (u ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&& 4 =
        (if c4 then 4 else 0) := u64_ext _ _ fun i hi => by
      rw [hX _ i hi, t4 i hi, ite4_bit c4 i hi]
      by_cases h0 : i = 2
      · subst h0; rw [hu 2 (by omega)]; cases c4 <;> simp
      · simp only [h0, decide_false, Bool.and_false]
    rw [e]; cases c4 <;> rfl

theorem base_low (p : BitVec 44) : ∀ i < 12, (⟨p.setWidth 64 <<< 12⟩ : UInt64).toBitVec.getLsbD i = false := by
  intro i hi
  show (p.setWidth 64 <<< 12).getLsbD i = false
  simp [BitVec.getLsbD_shiftLeft, hi]
theorem tag_bits (va : UInt64) (t : BitVec 27) (h : (⟨(t.signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12) :
    ∀ j, j < 52 → va.toBitVec.getLsbD (12 + j) = (t.signExtend 52).getLsbD j := by
  intro j hj
  have h2 := congrArg (fun u : UInt64 => u.toBitVec.getLsbD j) h
  simp only [UInt64.toBitVec_shiftRight, BitVec.ushiftRight_eq', BitVec.getLsbD_ushiftRight,
    BitVec.getLsbD_setWidth] at h2
  have e : (UInt64.toBitVec 12 % 64).toNat = 12 := rfl
  rw [e] at h2
  simp only [show j < 64 by omega, decide_true, Bool.true_and] at h2
  rw [h2, Nat.add_comm]

theorem canon_of_tag (va : UInt64) (t : BitVec 27) (h : (⟨(t.signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12) :
    va.toBitVec = (va.toBitVec.extractLsb 38 0).signExtend 64 := by
  have hb := tag_bits va t h
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  rw [BitVec.getLsbD_signExtend]
  simp only [BitVec.getLsbD_extractLsb, BitVec.msb_eq_getLsbD_last]
  by_cases h39 : i < 39
  · simp [h39, hi]
  · simp [h39, hi]
    have h1 := hb (i - 12) (by omega)
    have h2 := hb 26 (by omega)
    rw [show 12 + (i - 12) = i by omega] at h1
    rw [BitVec.getLsbD_signExtend] at h1 h2
    simp only [show i - 12 < 52 by omega, show ¬ (i - 12 < 27) by omega, show (26 : Nat) < 52 by omega,
      show (26 : Nat) < 27 by omega, decide_true, decide_false, Bool.true_and, ite_true, ite_false] at h1 h2
    rw [← BitVec.getLsbD_eq_getElem, ← BitVec.getLsbD_eq_getElem, h1, show 12 + 26 = 38 by rfl] at *
    rw [h2, BitVec.msb_eq_getLsbD_last]

theorem vpn_of_tag (va : UInt64) (t : BitVec 27) (h : (⟨(t.signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12) :
    (va.toBitVec.extractLsb 38 0).extractLsb 38 12 = t := by
  have hb := tag_bits va t h
  apply BitVec.eq_of_getLsbD_eq; intro j hj
  simp only [BitVec.getLsbD_extractLsb]
  have h1 := hb j (by omega)
  rw [BitVec.getLsbD_signExtend] at h1
  simp only [show j < 52 by omega, hj, decide_true, Bool.true_and, ite_true] at h1
  simp [show 12 + j ≤ 38 by omega, show j ≤ 38 - 12 by omega, h1, show j < 27 by omega, show 12 + j < 39 by omega]

theorem slot_toNat (va : UInt64) : (slot va).toNat = va.toNat / 4096 % 64 := by
  unfold slot
  rw [UInt64.toNat_toUSize]
  have h : ((va >>> 12) &&& 63).toNat < 64 := by
    rw [UInt64.toNat_and]; exact Nat.lt_of_lt_of_le (Nat.lt_succ_of_le Nat.and_le_right) (by decide)
  have hs : 64 ≤ 2 ^ System.Platform.numBits := by
    rcases System.Platform.numBits_eq with h | h <;> rw [h] <;> decide
  rw [Nat.mod_eq_of_lt (by omega), UInt64.toNat_and, UInt64.toNat_shiftRight]
  have e1 : (12 : UInt64).toNat % 64 = 12 := rfl
  have e2 : (63 : UInt64).toNat = 2 ^ 6 - 1 := rfl
  rw [e1, e2, Nat.and_two_pow_sub_one_eq_mod, Nat.shiftRight_eq_div_pow]

theorem hash_of_tag (va : UInt64) :
    tlb_hash ((va.toBitVec.extractLsb 38 0).extractLsb 38 12) = (slot va).toNat := by
  rw [slot_toNat]
  unfold tlb_hash
  simp only [BitVec.extractLsb_toNat, UInt64.toNat_toBitVec, Nat.shiftRight_eq_div_pow]
  simp only [Nat.reducePow, Nat.reduceSub, Nat.reduceAdd, Nat.pow_zero, Nat.div_one]
  omega

theorem noTag_ne (va : UInt64) : noTag ≠ va >>> 12 := by
  intro h
  have h1 := congrArg UInt64.toNat h
  rw [UInt64.toNat_shiftRight] at h1
  have e1 : noTag.toNat = 2 ^ 64 - 1 := rfl
  have e2 : (12 : UInt64).toNat % 64 = 12 := rfl
  rw [e1, e2, Nat.shiftRight_eq_div_pow] at h1
  have := va.toNat_lt
  omega

theorem paOf_some (a : Machine) (e : TLB_Entry) (h : entOK a e = true) :
    paOf a (some e) = ⟨e.ppn.setWidth 64 <<< 12⟩ ||| (if hitOK a e .InstructionFetch (privF a) then 1 else 0) |||
      (if hitOK a e .Read (privD a) then 2 else 0) ||| (if hitOK a e .Write (privD a) then 4 else 0) := by
  simp only [paOf, h, ite_true]

/-- **A lookup of the software TLB that gives an address is a hit**: Sail's slot holds an entry the table keeps, its
tag is the address's page number, its permission bit is set, and the address is its page base with the offset. -/
theorem look_hit (a : Machine) (bit va : UInt64) (hne : look4 (tagsOf a) (pasOf a) bit va ≠ 0) :
    ∃ e, a.tlb[(slot va).toNat]'(slot_lt va) = some e ∧ entOK a e = true ∧
      (⟨((entVpn e).signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12 ∧
      (paOf a (some e) &&& bit != 0) = true ∧
      look4 (tagsOf a) (pasOf a) bit va = (paOf a (some e) &&& 0xFFFFFFFFFFFFF000) ||| (va &&& 0xFFF) := by
  unfold look4 at hne ⊢
  have ht : (tagsOf a).uget (slot va) (slot_lt va) = tagOf a (a.tlb[(slot va).toNat]'(slot_lt va)) := by
    show (tagsOf a)[(slot va).toNat]'(slot_lt va) = _
    unfold tagsOf; simp [Vector.getElem_ofFn]; rfl
  have hp : (pasOf a).uget (slot va) (slot_lt va) = paOf a (a.tlb[(slot va).toNat]'(slot_lt va)) := by
    show (pasOf a)[(slot va).toNat]'(slot_lt va) = _
    unfold pasOf; simp [Vector.getElem_ofFn]; rfl
  simp only [ht, hp] at hne ⊢
  generalize a.tlb[(slot va).toNat]'(slot_lt va) = s at hne ⊢
  cases s with
  | none => simp [tagOf, noTag_ne va] at hne
  | some e =>
    by_cases hok : entOK a e = true
    · have htag : tagOf a (some e) = ⟨((entVpn e).signExtend 52).setWidth 64⟩ := by simp [tagOf, hok]
      rw [htag] at hne ⊢
      by_cases hteq : (⟨((entVpn e).signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12
      · simp only [hteq, beq_self_eq_true, ite_true] at hne ⊢
        by_cases hb : (paOf a (some e) &&& bit != 0) = true
        · exact ⟨e, rfl, hok, hteq, hb, by rw [ite_eq_left hb]⟩
        · exact absurd (by rw [ite_eq_right hb]) hne
      · simp [hteq] at hne
    · simp [tagOf, hok, noTag_ne va] at hne

/-- Two machines that agree on what a Bare translation or a TLB hit reads: `mstatus`, `satp`, the privilege and
Sail's TLB. -/
structure SameXl (a a' : Machine) : Prop where
  mstatus : a'.csr.mstatus = a.csr.mstatus
  satp : a'.csr.satp = a.csr.satp
  priv : a'.priv = a.priv
  tlb : a'.tlb = a.tlb

theorem translationMode_congr {a a' : Machine} (hs : SameXl a a') (p : Priv) :
    translationMode a' p = translationMode a p := by
  unfold translationMode; rw [hs.satp]

theorem tlb_get_ppn_zero (e : TLB_Entry) (hl : e.levelMask = 0#45) (vpn : BitVec 27) : tlb_get_ppn e vpn = e.ppn := by
  unfold tlb_get_ppn
  rw [hl]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp [BitVec.getLsbD_setWidth, hi, show i < 64 by omega]

theorem pa_bits (p : BitVec 44) (va : UInt64) :
    (p ++ va.toBitVec.extractLsb 11 0).zeroExtend 64 = (⟨p.setWidth 64 <<< 12⟩ ||| (va &&& 0xFFF) : UInt64).toBitVec := by
  have t : ∀ i < 64, (0xFFF : UInt64).toBitVec.getLsbD i = decide (i < 12) := by decide
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [UInt64.toBitVec_or, UInt64.toBitVec_and, BitVec.getLsbD_or, BitVec.getLsbD_and, t i hi]
  show ((p ++ va.toBitVec.extractLsb 11 0).setWidth 64).getLsbD i =
    ((p.setWidth 64 <<< 12).getLsbD i || va.toBitVec.getLsbD i && decide (i < 12))
  rw [BitVec.getLsbD_setWidth, BitVec.getLsbD_append, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth]
  by_cases h12 : i < 12
  · simp [h12, hi, BitVec.getLsbD_extractLsb]
  · by_cases h56 : i < 56
    · simp [h12, hi, show i - 12 < 44 by omega, show i < 64 by omega, show i - 12 < 64 by omega]
    · simp [h12, h56, hi, show ¬ (i - 12 < 44) by omega, BitVec.getLsbD_of_ge p (i - 12) (by omega)]

/-- **A hit of the software TLB is a hit of Sail's TLB**: on a machine that agrees on `mstatus`, `satp`, the privilege
and the TLB, the translation (not Bare) finds the entry, passes its permission check with no A/D update, gives the
entry's page with the address's offset, and leaves the machine unchanged. -/
theorem translate_hit (a a' : Machine) (hs : SameXl a a') (va : UInt64) (e : TLB_Entry) (ac : AccessType)
    (he : a.tlb[(slot va).toNat]'(slot_lt va) = some e) (hok : entOK a e = true)
    (htag : (⟨((entVpn e).signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12)
    (hhit : hitOK a e ac (effectivePrivilege ac a.csr.mstatus a.priv) = true)
    (hmode : isBare (translationMode a (effectivePrivilege ac a.csr.mstatus a.priv)) = false) :
    translateAddr a' va.toBitVec ac = (.Ok (⟨e.ppn.setWidth 64 <<< 12⟩ ||| (va &&& 0xFFF) : UInt64).toBitVec, a') := by
  have hcanon := canon_of_tag va (entVpn e) htag
  have hvpn := vpn_of_tag va (entVpn e) htag
  have hh2 : tlb_hash (entVpn e) = (slot va).toNat := by rw [← hvpn]; exact hash_of_tag va
  unfold entOK at hok
  simp only [Bool.and_eq_true, beq_iff_eq] at hok
  obtain ⟨hl, hmatch⟩ := hok
  unfold hitOK at hhit
  simp only [Bool.and_eq_true, Option.isNone_iff_eq_none] at hhit
  obtain ⟨hperm, hupd⟩ := hhit
  unfold translateAddr
  dsimp only
  rw [hs.mstatus, hs.priv, translationMode_congr hs]
  generalize effectivePrivilege ac a.csr.mstatus a.priv = p at hperm hupd hmode ⊢
  cases hm : translationMode a p with
  | Bare => simp [isBare, hm] at hmode
  | _ =>
    all_goals
      simp only [← hcanon, bne_self_eq_false, Bool.false_eq_true, ite_false]
      rw [hvpn]
      unfold translate lookup_TLB
      dsimp only
      rw [hs.tlb, hh2, getElem!_pos a.tlb (slot va).toNat (slot_lt va), he, hs.satp]
      simp only [hmatch, ite_true]
      unfold translate_TLB_hit
      dsimp only
      simp only [hperm, hupd, Bool.not_true, Bool.false_eq_true, ite_false, tlb_get_ppn_zero e hl, pa_bits]

theorem effPriv_write (ms : BitVec 64) (p : Priv) :
    effectivePrivilege .Write ms p = effectivePrivilege .Read ms p := rfl

/-- **Bare data translation**: when data accesses are not translated (`bareD`), a translation of a load or a store
gives the address itself and leaves the machine unchanged. -/
theorem bareD_ok (a a' : Machine) (hs : SameXl a a') (hb : bareDOf a = true) (va : BitVec 64) (ac : AccessType)
    (hac : ac = .Read ∨ ac = .Write) : translateAddr a' va ac = (.Ok va, a') := by
  unfold bareDOf privD at hb
  have hm : translationMode a (effectivePrivilege .Read a.csr.mstatus a.priv) = .Bare := by
    revert hb; cases translationMode a _ <;> simp [isBare]
  unfold translateAddr
  dsimp only
  rw [hs.mstatus, hs.priv, translationMode_congr hs]
  rcases hac with rfl | rfl
  · rw [hm]
  · rw [effPriv_write, hm]

/-- **Bare fetch translation**: when fetches are not translated (`bareF`), a fetch's translation gives the address
itself and leaves the machine unchanged. -/
theorem bareF_ok (a a' : Machine) (hs : SameXl a a') (hb : bareFOf a = true) (va : BitVec 64) :
    translateAddr a' va .InstructionFetch = (.Ok va, a') := by
  unfold bareFOf privF at hb
  have hm : translationMode a (effectivePrivilege .InstructionFetch a.csr.mstatus a.priv) = .Bare := by
    revert hb; cases translationMode a _ <;> simp [isBare]
  unfold translateAddr
  dsimp only
  rw [hs.mstatus, hs.priv, translationMode_congr hs, hm]

theorem bareD_false (a : Machine) (hb : ¬ bareDOf a = true) :
    isBare (translationMode a (effectivePrivilege .Read a.csr.mstatus a.priv)) = false := by
  unfold bareDOf privD at hb; simpa using hb

theorem bareF_false (a : Machine) (hb : ¬ bareFOf a = true) :
    isBare (translationMode a (effectivePrivilege .InstructionFetch a.csr.mstatus a.priv)) = false := by
  unfold bareFOf privF at hb; simpa using hb

/-! ## The superpage

`lookSP` (`Fast_Engine/Tlb.lean`) hits when the address is in the superpage `spOf` keeps, the permission bit is set,
and both PTEs read from the pages are the ones the entry needs. Then Sail's translation gives `lookSP`'s address and
leaves the machine unchanged (`sp_trans`): on slot 0 Sail's TLB hits the superpage's entry; on any other slot, which
holds no matching 4 KiB entry (the 4 KiB table's tag missed, `miss_of_tag`), Sail walks the page table: the walk reads
the two PTEs (`pte_read`, `walk_2M`, `walk_1G`), finds the leaf, and `add_to_TLB` writes the entry slot 0 already holds
(`sp1_translate`, `sp2_translate`). The PPN of the walk and of the hit are the same (`ppn_hit`), and with the page
offset they are `lookSP`'s address (`sp_pa`). -/

/-- The bits of a superpage's tag test: `va >>> sh = tag4 rv >>> s`, with `sh = 12 + n` and `s = n`, gives `va`'s bits
from `12 + n` up as the sign-extended page number's. -/
theorem sp_tag_bits (va : UInt64) (rv : BitVec 27) (s : UInt64) (n : Nat)
    (hs : (s.toBitVec % 64).toNat = n) (h : (va >>> 12) >>> s = tag4 rv >>> s) :
    ∀ j, n ≤ j → j < 52 → va.toBitVec.getLsbD (12 + j) = (rv.signExtend 52).getLsbD j := by
  intro j hj1 hj2
  have h2 := congrArg (fun u : UInt64 => u.toBitVec.getLsbD (j - n)) h
  simp only [UInt64.toBitVec_shiftRight, BitVec.ushiftRight_eq', BitVec.getLsbD_ushiftRight, tag4,
    BitVec.getLsbD_setWidth, hs, show (UInt64.toBitVec 12 % 64).toNat = 12 from rfl] at h2
  rw [show 12 + (n + (j - n)) = 12 + j by omega, show n + (j - n) = j by omega] at h2
  simp only [show j < 64 by omega, decide_true, Bool.true_and] at h2
  exact h2

/-- A superpage's tag test makes the address canonical for Sv39 (`n ≤ 26`: the page number's sign bit is tested). -/
theorem sp_canon (va : UInt64) (rv : BitVec 27) (n : Nat) (hn : n ≤ 26)
    (hb : ∀ j, n ≤ j → j < 52 → va.toBitVec.getLsbD (12 + j) = (rv.signExtend 52).getLsbD j) :
    va.toBitVec = (va.toBitVec.extractLsb 38 0).signExtend 64 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  rw [BitVec.getLsbD_signExtend]
  simp only [BitVec.getLsbD_extractLsb, BitVec.msb_eq_getLsbD_last]
  by_cases h39 : i < 39
  · simp [h39, hi]
  · simp [h39, hi]
    have h1 := hb (i - 12) (by omega) (by omega)
    have h2 := hb 26 (by omega) (by omega)
    rw [show 12 + (i - 12) = i by omega] at h1
    rw [BitVec.getLsbD_signExtend] at h1 h2
    simp only [show i - 12 < 52 by omega, show ¬ (i - 12 < 27) by omega, show (26 : Nat) < 52 by omega,
      show (26 : Nat) < 27 by omega, decide_true, decide_false, Bool.true_and, ite_true, ite_false] at h1 h2
    rw [← BitVec.getLsbD_eq_getElem, ← BitVec.getLsbD_eq_getElem, h1, show 12 + 26 = 38 by rfl] at *
    rw [h2, BitVec.msb_eq_getLsbD_last]

/-- The page number's bits from `n` up are the superpage's. -/
theorem sp_vpn_bits (va : UInt64) (rv : BitVec 27) (n : Nat)
    (hb : ∀ j, n ≤ j → j < 52 → va.toBitVec.getLsbD (12 + j) = (rv.signExtend 52).getLsbD j) :
    ∀ j, n ≤ j → j < 27 → ((va.toBitVec.extractLsb 38 0).extractLsb 38 12).getLsbD j = rv.getLsbD j := by
  intro j hj1 hj2
  have h1 := hb j hj1 (by omega)
  rw [BitVec.getLsbD_signExtend] at h1
  simp only [show j < 52 by omega, hj2, decide_true, Bool.true_and, ite_true] at h1
  simp [BitVec.getLsbD_extractLsb, show 12 + j ≤ 38 by omega, show j ≤ 38 - 12 by omega, h1, hj2,
    show 12 + j < 39 by omega]

/-- The leaf tests (`leafOK`) taken apart. -/
theorem leafOK_parts (p : BitVec 64) (l : Nat) (h : leafOK p l = true) :
    ext_bits_of_PTE p = 0#10 ∧ _get_PTE_Flags_V (p.extractLsb 7 0) = 1#1 ∧
    (_get_PTE_Flags_W (p.extractLsb 7 0) == 1#1 && _get_PTE_Flags_R (p.extractLsb 7 0) == 0#1) = false ∧
    pte_is_non_leaf (p.extractLsb 7 0) = false ∧ (PPN_of_PTE p).extractLsb' 0 (9 * l) = 0#(9 * l) := by
  unfold leafOK at h
  simp only [Bool.and_eq_true, beq_iff_eq, Bool.not_eq_true'] at h
  obtain ⟨⟨⟨⟨h1, h2⟩, h3⟩, h4⟩, h5⟩ := h
  exact ⟨h1, h2, h3, h4, h5⟩

/-- With no extension bits, `pte_is_invalid` reads no extension flag: not valid, or W without R. -/
theorem pte_is_invalid_ext0 (m : Machine) (f : BitVec 8) :
    pte_is_invalid m f 0#10 =
      (_get_PTE_Flags_V f == 0#1 || (_get_PTE_Flags_W f == 1#1 && _get_PTE_Flags_R f == 0#1)) := by
  have h1 : (_get_PTE_Ext_N 0#10 != 0#1) = false := by decide
  have h2 : (_get_PTE_Ext_PBMT 0#10 != 0#2) = false := by decide
  have h3 : (_get_PTE_Ext_RSW_60t59b 0#10 != 0#2) = false := by decide
  have h4 : (_get_PTE_Ext_reserved 0#10 != 0#5) = false := by decide
  unfold pte_is_invalid
  simp only [h1, h2, h3, h4, Bool.false_and, Bool.or_false]

/-- A valid leaf with no extension bits is not invalid. -/
theorem leaf_valid (m : Machine) (p : BitVec 64) (l : Nat) (h : leafOK p l = true) :
    pte_is_invalid m (p.extractLsb 7 0) (ext_bits_of_PTE p) = false := by
  obtain ⟨h1, h2, h3, -, -⟩ := leafOK_parts p l h
  rw [h1, pte_is_invalid_ext0, h2, h3]; rfl

theorem bit_cmask (i : Nat) (hi : i < 64) :
    (0xFFFFFFFFFFFFFC0F : UInt64).toBitVec.getLsbD i = decide (i < 4 ∨ 10 ≤ i) := by
  have t : ∀ i < 64, (0xFFFFFFFFFFFFFC0F : UInt64).toBitVec.getLsbD i = decide (i < 4 ∨ 10 ≤ i) := by decide
  exact t i hi
theorem bit_one64 (i : Nat) (hi : i < 64) : (1 : UInt64).toBitVec.getLsbD i = decide (i = 0) := by
  have t : ∀ i < 64, (1 : UInt64).toBitVec.getLsbD i = decide (i = 0) := by decide
  exact t i hi
theorem bit_x20 (i : Nat) (hi : i < 64) : (0x20 : UInt64).toBitVec.getLsbD i = decide (i = 5) := by
  have t : ∀ i < 64, (0x20 : UInt64).toBitVec.getLsbD i = decide (i = 5) := by decide
  exact t i hi
theorem bit_zero64 (i : Nat) : (0 : UInt64).toBitVec.getLsbD i = false := by
  simp

/-- The bits of the root table entry's mask (`sp1`'s `rm`). -/
theorem rm_bit (g : Bool) (i : Nat) (hi : i < 64) :
    ((0xFFFFFFFFFFFFFC0F : UInt64) ||| (if g then 0 else 0x20)).toBitVec.getLsbD i =
      (decide (i < 4 ∨ 10 ≤ i) || (decide (i = 5) && !g)) := by
  rw [UInt64.toBitVec_or, BitVec.getLsbD_or, bit_cmask i hi]
  cases g
  · simp only [Bool.false_eq_true, ite_false, bit_x20 i hi, Bool.not_false, Bool.and_true]
  · simp only [ite_true, bit_zero64, Bool.not_true, Bool.and_false]

/-- The bits of the root table entry's expected value (`sp1`'s `re`). -/
theorem re_bit (T : BitVec 44) (g gl : Bool) (i : Nat) (hi : i < 64) :
    ((⟨T.setWidth 64 <<< 10⟩ : UInt64) ||| 1 ||| (if !g && gl then 0x20 else 0)).toBitVec.getLsbD i =
      ((decide (10 ≤ i) && T.getLsbD (i - 10)) || decide (i = 0) || (decide (i = 5) && (!g && gl))) := by
  have e1 : (⟨T.setWidth 64 <<< 10⟩ : UInt64).toBitVec.getLsbD i = (decide (10 ≤ i) && T.getLsbD (i - 10)) := by
    show (T.setWidth 64 <<< 10).getLsbD i = _
    rw [BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth]
    by_cases h10 : 10 ≤ i
    · by_cases h54 : i - 10 < 44
      · simp [h10, h54, hi, show ¬ i < 10 by omega, show i - 10 < 64 by omega]
      · simp [h10, h54, hi, show ¬ i < 10 by omega, BitVec.getLsbD_of_ge T (i - 10) (by omega)]
    · simp [h10, show i < 10 by omega]
  rw [UInt64.toBitVec_or, UInt64.toBitVec_or, BitVec.getLsbD_or, BitVec.getLsbD_or, e1, bit_one64 i hi]
  cases (!g && gl)
  · simp only [Bool.false_eq_true, ite_false, bit_zero64, Bool.or_false, Bool.and_false]
  · simp only [ite_true, bit_x20 i hi, Bool.and_true]

/-- A bit the mask keeps is the expected value's. -/
theorem masked_bit (R M E : UInt64) (h : R &&& M = E) (i : Nat) (hm : M.toBitVec.getLsbD i = true) :
    R.toBitVec.getLsbD i = E.toBitVec.getLsbD i := by
  have h2 := congrArg (fun u : UInt64 => u.toBitVec.getLsbD i) h
  simp only [UInt64.toBitVec_and, BitVec.getLsbD_and, hm, Bool.and_true] at h2
  exact h2

/-- The root table entry of a 2 MiB walk, from `lookSP`'s mask test: valid with no extension bits, not a leaf, a
pointer to `T`, and its G bit `gl` unless the leaf's G bit (`g`) makes the entry global anyway. -/
theorem root_facts (m : Machine) (R : UInt64) (T : BitVec 44) (g gl : Bool)
    (h : R &&& (0xFFFFFFFFFFFFFC0F ||| (if g then 0 else 0x20)) =
      ⟨T.setWidth 64 <<< 10⟩ ||| 1 ||| (if !g && gl then 0x20 else 0)) :
    pte_is_invalid m (R.toBitVec.extractLsb 7 0) (ext_bits_of_PTE R.toBitVec) = false ∧
    pte_is_non_leaf (R.toBitVec.extractLsb 7 0) = true ∧ PPN_of_PTE R.toBitVec = T ∧
    (g = false → (_get_PTE_Flags_G (R.toBitVec.extractLsb 7 0) == 1#1) = gl) := by
  have rb : ∀ i, i < 64 → (i < 4 ∨ 10 ≤ i ∨ (i = 5 ∧ g = false)) →
      R.toBitVec.getLsbD i = ((decide (10 ≤ i) && T.getLsbD (i - 10)) || decide (i = 0) ||
        (decide (i = 5) && (!g && gl))) := by
    intro i hi hm
    rw [masked_bit R _ _ h i (by
      rw [rm_bit g i hi]
      rcases hm with hm | hm | ⟨hm, hg⟩
      · simp [hm]
      · simp [hm]
      · subst hm hg; rfl), re_bit T g gl i hi]
  have hext : ext_bits_of_PTE R.toBitVec = 0#10 := by
    apply BitVec.eq_of_getLsbD_eq; intro j hj
    unfold ext_bits_of_PTE
    simp only [BitVec.getLsbD_extractLsb, BitVec.getLsbD_zero, show j ≤ 63 - 54 by omega, decide_true,
      Bool.true_and]
    rw [rb (54 + j) (by omega) (.inr (.inl (by omega)))]
    simp [show 54 + j ≠ 0 by omega, show 54 + j ≠ 5 by omega, BitVec.getLsbD_of_ge T (54 + j - 10) (by omega)]
  have bit1 : ∀ i, i < 4 → (R.toBitVec.extractLsb 7 0).getLsbD i = decide (i = 0) := by
    intro i hi
    have r := rb i (by omega) (.inl hi)
    rw [BitVec.getLsbD_extractLsb, Nat.zero_add, r]
    by_cases h0 : i = 0
    · subst h0; rfl
    · simp [h0, show ¬ 10 ≤ i by omega, show i ≠ 5 by omega, show i ≤ 7 - 0 by omega]
  have hV : _get_PTE_Flags_V (R.toBitVec.extractLsb 7 0) = 1#1 := by
    apply BitVec.eq_of_getLsbD_eq; intro j hj
    have : j = 0 := by omega
    subst this; unfold _get_PTE_Flags_V
    rw [BitVec.getLsbD_extractLsb, Nat.zero_add, bit1 0 (by omega)]; rfl
  have hz : ∀ i, 1 ≤ i → i < 4 → (R.toBitVec.extractLsb 7 0).extractLsb i i = 0#(i - i + 1) := by
    intro i h1 h2
    apply BitVec.eq_of_getLsbD_eq; intro j hj
    have : j = 0 := by omega
    subst this
    rw [BitVec.getLsbD_extractLsb]
    simp only [Nat.add_zero]
    rw [bit1 i h2]
    simp [show i ≠ 0 by omega]
  refine ⟨?_, ?_, ?_, ?_⟩
  · rw [hext, pte_is_invalid_ext0, hV]
    unfold _get_PTE_Flags_W; rw [hz 2 (by omega) (by omega)]; rfl
  · unfold pte_is_non_leaf _get_PTE_Flags_X _get_PTE_Flags_W _get_PTE_Flags_R
    rw [hz 3 (by omega) (by omega), hz 2 (by omega) (by omega), hz 1 (by omega) (by omega)]; rfl
  · apply BitVec.eq_of_getLsbD_eq; intro j hj
    unfold PPN_of_PTE
    simp only [BitVec.getLsbD_extractLsb, show j ≤ 53 - 10 by omega, decide_true, Bool.true_and]
    rw [rb (10 + j) (by omega) (.inr (.inl (by omega)))]
    simp [show 10 + j ≠ 0 by omega, show 10 + j ≠ 5 by omega, show 10 + j - 10 = j by omega, hj]
  · intro hg
    have h5 := rb 5 (by omega) (.inr (.inr ⟨rfl, hg⟩))
    simp only [show ¬ (10 ≤ 5) by omega, decide_false, Bool.false_and, show ¬ ((5 : Nat) = 0) by omega,
      Bool.false_or, decide_true, Bool.true_and, hg, Bool.not_false] at h5
    unfold _get_PTE_Flags_G
    cases hgl : gl
    · rw [hgl] at h5
      have : (R.toBitVec.extractLsb 7 0).extractLsb 5 5 = 0#1 := by
        apply BitVec.eq_of_getLsbD_eq; intro j hj
        have : j = 0 := by omega
        subst this
        rw [BitVec.getLsbD_extractLsb, BitVec.getLsbD_extractLsb, h5]; rfl
      rw [this]; rfl
    · rw [hgl] at h5
      have : (R.toBitVec.extractLsb 7 0).extractLsb 5 5 = 1#1 := by
        apply BitVec.eq_of_getLsbD_eq; intro j hj
        have : j = 0 := by omega
        subst this
        rw [BitVec.getLsbD_extractLsb, BitVec.getLsbD_extractLsb, h5]; rfl
      rw [this]; rfl

/-- **Sail's walk to a 2 MiB leaf**: from the root table at `base`, the root entry (read at the walk's address) is a
valid pointer with no extension bits to the table `T`, whose entry for the page number is a valid leaf `p` aligned to
2 MiB that passes the permission check: the walk gives `p`'s page with the page number's low 9 bits, at level 1. -/
theorem walk_2M (a' : Machine) (vpn : BitVec 27) (ac : AccessType) (priv : Priv) (mxr dsum : Bool)
    (base : BitVec 44) (r p : BitVec 64) (T : BitVec 44)
    (hr : mem_read a' .Read (((base ++ vpn.extractLsb' (2 * 9) 9) ++ 0#3).zeroExtend 64) 8 = .Ok r)
    (hrv : pte_is_invalid a' (r.extractLsb 7 0) (ext_bits_of_PTE r) = false)
    (hrn : pte_is_non_leaf (r.extractLsb 7 0) = true) (hrp : PPN_of_PTE r = T)
    (hp : mem_read a' .Read (((T ++ vpn.extractLsb' (1 * 9) 9) ++ 0#3).zeroExtend 64) 8 = .Ok p)
    (hleaf : leafOK p 1 = true) (hperm : check_PTE_permission ac priv mxr dsum (p.extractLsb 7 0) = true) :
    pt_walk a' vpn ac priv mxr dsum base 2 false =
      .Ok { ppn := ((PPN_of_PTE p >>> (9 * 1)) <<< (9 * 1)) ||| (vpn.zeroExtend 44 &&& ((1#44 <<< (9 * 1)) - 1#44)),
            pte := p, pteAddr := ((T ++ vpn.extractLsb' (1 * 9) 9) ++ 0#3).zeroExtend 64, level := 1,
            global := (false || _get_PTE_Flags_G (r.extractLsb 7 0) == 1#1) ||
              _get_PTE_Flags_G (p.extractLsb 7 0) == 1#1 } := by
  obtain ⟨-, -, -, hpn, hal⟩ := leafOK_parts p 1 hleaf
  have hpv := leaf_valid a' p 1 hleaf
  rw [pt_walk]
  simp only [hr]
  rw [show (BitVec.cast (by decide : 8 * 8 = 64) r : BitVec 64) = r from rfl]
  simp only [hrv, Bool.false_eq_true, ite_false, hrn, ite_true, hrp]
  rw [pt_walk]
  simp only [hp]
  rw [show (BitVec.cast (by decide : 8 * 8 = 64) p : BitVec 64) = p from rfl]
  simp only [hpv, Bool.false_eq_true, ite_false, hpn, hal, hperm]
  simp

/-- **Sail's walk to a 1 GiB leaf**: the root entry for the page number is a valid leaf `p` aligned to 1 GiB that
passes the permission check. -/
theorem walk_1G (a' : Machine) (vpn : BitVec 27) (ac : AccessType) (priv : Priv) (mxr dsum : Bool)
    (base : BitVec 44) (p : BitVec 64)
    (hp : mem_read a' .Read (((base ++ vpn.extractLsb' (2 * 9) 9) ++ 0#3).zeroExtend 64) 8 = .Ok p)
    (hleaf : leafOK p 2 = true) (hperm : check_PTE_permission ac priv mxr dsum (p.extractLsb 7 0) = true) :
    pt_walk a' vpn ac priv mxr dsum base 2 false =
      .Ok { ppn := ((PPN_of_PTE p >>> (9 * 2)) <<< (9 * 2)) ||| (vpn.zeroExtend 44 &&& ((1#44 <<< (9 * 2)) - 1#44)),
            pte := p, pteAddr := ((base ++ vpn.extractLsb' (2 * 9) 9) ++ 0#3).zeroExtend 64, level := 2,
            global := false || _get_PTE_Flags_G (p.extractLsb 7 0) == 1#1 } := by
  obtain ⟨-, -, -, hpn, hal⟩ := leafOK_parts p 2 hleaf
  have hpv := leaf_valid a' p 2 hleaf
  rw [pt_walk]
  simp only [hp]
  rw [show (BitVec.cast (by decide : 8 * 8 = 64) p : BitVec 64) = p from rfl]
  simp only [hpv, Bool.false_eq_true, ite_false, hpn, hal, hperm]
  simp

/-- The page number with its low `s` bits cleared (`add_to_TLB`'s `vpn &&& ~~~levelMask`) is the superpage's. -/
theorem vpn_clear (vpn rv : BitVec 27) (s : Nat) (M : BitVec 27) (hM : ∀ j < 27, M.getLsbD j = decide (j < s))
    (hlow : ∀ j < s, rv.getLsbD j = false) (hhi : ∀ j, s ≤ j → j < 27 → vpn.getLsbD j = rv.getLsbD j) :
    vpn &&& ~~~M = rv := by
  apply BitVec.eq_of_getLsbD_eq; intro j hj
  rw [BitVec.getLsbD_and, BitVec.getLsbD_not, hM j hj]
  by_cases hs : j < s
  · rw [hlow j hs]; simp [hs]
  · rw [hhi j (by omega) hj]; simp [hs, hj]

/-- The low bits of a page number from its `extractLsb'` being zero. -/
theorem low_zero {w : Nat} (rv : BitVec w) (s : Nat) (h : rv.extractLsb' 0 s = 0#s) : ∀ j < s, rv.getLsbD j = false := by
  intro j hj
  have := congrArg (fun v : BitVec s => v.getLsbD j) h
  simp only [BitVec.getLsbD_extractLsb', hj, decide_true, Bool.true_and, Nat.zero_add, BitVec.getLsbD_zero] at this
  exact this

/-- The 9 page-number bits from `o` are the superpage's when the bits from `s ≤ o` are. -/
theorem vpn_part (vpn rv : BitVec 27) (s o : Nat) (ho : s ≤ o) (ho2 : o + 9 ≤ 27)
    (hhi : ∀ j, s ≤ j → j < 27 → vpn.getLsbD j = rv.getLsbD j) : vpn.extractLsb' o 9 = rv.extractLsb' o 9 := by
  apply BitVec.eq_of_getLsbD_eq; intro j hj
  simp only [BitVec.getLsbD_extractLsb', hj, decide_true, Bool.true_and]
  exact hhi (o + j) (by omega) (by omega)

/-- A superpage's page number hashes to slot 0. -/
theorem hash_zero (rv : BitVec 27) (s : Nat) (hs : 6 ≤ s) (hlow : ∀ j < s, rv.getLsbD j = false) : tlb_hash rv = 0 := by
  unfold tlb_hash
  have : rv.extractLsb 5 0 = 0#6 := by
    apply BitVec.eq_of_getLsbD_eq; intro j hj
    simp only [BitVec.getLsbD_extractLsb, BitVec.getLsbD_zero]
    simp [show j ≤ 5 - 0 by omega, hlow j (by omega)]
  rw [this]; rfl

/-- The PPN `add_to_TLB` keeps of a walk's result (its low `s` bits cleared) is the leaf's, aligned. -/
theorem ppn_clear (P : BitVec 44) (vpn : BitVec 27) (s : Nat) (M L : BitVec 44)
    (hM : ∀ j < 44, M.getLsbD j = decide (j < s)) (hL : ∀ j < 44, L.getLsbD j = decide (j < s))
    (hlow : ∀ j < s, P.getLsbD j = false) :
    (((P >>> s) <<< s) ||| (vpn.zeroExtend 44 &&& L)) &&& ~~~M = P := by
  apply BitVec.eq_of_getLsbD_eq; intro j hj
  simp only [BitVec.getLsbD_and, BitVec.getLsbD_or, BitVec.getLsbD_not, BitVec.getLsbD_shiftLeft,
    BitVec.getLsbD_ushiftRight, hM j hj, hL j hj, hj, decide_true, Bool.true_and]
  by_cases hs : j < s
  · simp [hs, hlow j hs]
  · simp [hs, show s + (j - s) = j by omega]

/-- The PPN of a walk's result and of a TLB hit on the superpage's entry are the same. -/
theorem ppn_hit (P : BitVec 44) (vpn : BitVec 27) (s : Nat) (hs : s ≤ 27) (L : BitVec 44) (LM : BitVec 45)
    (hL : ∀ j < 44, L.getLsbD j = decide (j < s)) (hLM : ∀ j < 45, LM.getLsbD j = decide (j < s))
    (hlow : ∀ j < s, P.getLsbD j = false) :
    ((P.zeroExtend 64 ||| (vpn.signExtend 64 &&& LM.zeroExtend 64)).truncate 44) =
      ((P >>> s) <<< s) ||| (vpn.zeroExtend 44 &&& L) := by
  apply BitVec.eq_of_getLsbD_eq; intro j hj
  simp only [BitVec.truncate_eq_setWidth, BitVec.getLsbD_setWidth, BitVec.getLsbD_or, BitVec.getLsbD_and,
    BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_signExtend, hL j hj, hj, decide_true,
    Bool.true_and, show j < 64 by omega]
  by_cases hjs : j < s
  · rw [hLM j (by omega)]
    simp [hjs, hlow j hjs, show j < 27 by omega]
  · rw [hLM j (by omega)]
    simp [hjs, show s + (j - s) = j by omega]

/-- **The superpage's physical address**: the walk's PPN with the page offset (Sail's result) is `lookSP`'s base with
the superpage offset. -/
theorem sp_pa (va : UInt64) (P : BitVec 44) (s : Nat) (hs : s ≤ 27) (L : BitVec 44)
    (hL : ∀ j < 44, L.getLsbD j = decide (j < s)) (c1 c2 c4 : Bool)
    (O : UInt64) (hO : ∀ i < 64, O.toBitVec.getLsbD i = decide (i < 12 + s)) :
    ((((P >>> s) <<< s) ||| (((va.toBitVec.extractLsb 38 0).extractLsb 38 12).zeroExtend 44 &&& L)) ++
        va.toBitVec.extractLsb 11 0).zeroExtend 64 =
      (((⟨P.setWidth 64 <<< 12⟩ ||| (if c1 then 1 else 0) ||| (if c2 then 2 else 0) ||| (if c4 then 4 else 0)) &&&
        ~~~O) ||| (va &&& O) : UInt64).toBitVec := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  have hP : (⟨P.setWidth 64 <<< 12⟩ : UInt64).toBitVec = P.setWidth 64 <<< 12 := rfl
  simp only [UInt64.toBitVec_or, UInt64.toBitVec_and, UInt64.toBitVec_not, hP, BitVec.getLsbD_or,
    BitVec.getLsbD_and, BitVec.getLsbD_not, hO i hi, ite1_bit c1 i hi, ite2_bit c2 i hi, ite4_bit c4 i hi,
    BitVec.getLsbD_setWidth, BitVec.getLsbD_append, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ushiftRight,
    BitVec.getLsbD_extractLsb, hi, decide_true, Bool.true_and]
  by_cases h12 : i < 12
  · simp [h12, show i < 11 - 0 + 1 by omega, show i < 12 + s by omega]
  · by_cases hss : i < 12 + s
    · have hL' := hL (i - 12) (by omega)
      simp only [show ¬ (i < 11 - 0 + 1) by omega, ite_false, show i - (11 - 0 + 1) = i - 12 by omega, hL', hss,
        show i - 12 < s by omega, decide_true, decide_false, Bool.not_true, Bool.not_false, Bool.and_false,
        Bool.false_and, Bool.false_or, Bool.and_true, Bool.true_and, show i - 12 < 44 by omega,
        show i - 12 < 38 - 12 + 1 by omega, show 12 + (i - 12) < 38 - 0 + 1 by omega, Bool.or_false,
        show 0 + (12 + (i - 12)) = i by omega]
    · by_cases h56 : i < 56
      · have hL' := hL (i - 12) (by omega)
        simp only [show ¬ (i < 11 - 0 + 1) by omega, ite_false, show i - (11 - 0 + 1) = i - 12 by omega, hL', hss,
          show ¬ (i - 12 < s) by omega, decide_true, decide_false, Bool.not_true, Bool.not_false, Bool.and_false,
          Bool.false_and, Bool.false_or, Bool.and_true, Bool.true_and, show i - 12 < 44 by omega, Bool.or_false,
          show ¬ (i < 12) by omega, show s + (i - 12 - s) = i - 12 by omega, show i ≠ 0 by omega,
          show i ≠ 1 by omega, show i ≠ 2 by omega, show i < 64 by omega, show i - 12 < 64 by omega]
      · simp only [show ¬ (i < 11 - 0 + 1) by omega, ite_false, show i - (11 - 0 + 1) = i - 12 by omega, hss,
          show ¬ (i - 12 < 44) by omega, decide_false, Bool.false_and, Bool.false_or, Bool.not_false,
          Bool.and_true, show ¬ (i < 12) by omega, show i ≠ 0 by omega, show i ≠ 1 by omega,
          show i ≠ 2 by omega, Bool.and_false, Bool.or_false, BitVec.getLsbD_of_ge P (i - 12) (by omega)]

/-- What a walk of the superpage reads of the machine the translation runs on: its memory is the pages below 2^32,
and its HTIF is the machine's whose fields the fast path reads. -/
structure SameMem (a a' : Machine) (pages : Pages) : Prop where
  pok : PagesOK pages
  mem : ∃ hi, a'.mem = viewMem64 pages hi
  htif : a'.htif = a.htif

/-- **A PTE read**: a double word at a plain RAM address is the pages' `rd64` there. -/
theorem pte_read (a a' : Machine) (pages : Pages) (hm : SameMem a a' pages) (pa : BitVec 64)
    (hr : ramOK8 (hBounds a.htif.tohost_base) ⟨pa⟩ = true) :
    mem_read a' .Read pa 8 = .Ok (rd64 pages (⟨pa⟩ : UInt64).toUInt32).toBitVec := by
  have hr' : ramOK (hotOf a) ⟨pa⟩ 7 = true := hr
  obtain ⟨hal, hend, h32⟩ := ramOK_al _ _ _ 8 (.inr (.inr (.inr ⟨rfl, rfl⟩))) hr'
  obtain ⟨hi, hmem⟩ := hm.mem
  have e1 : (⟨pa⟩ : UInt64).toNat = pa.toNat := rfl
  rw [e1] at hal hend h32
  have := mem_read_ramA a a' hm.htif ⟨pa⟩ 7 hr' pa 8 (Nat.le_of_eq e1) (by rw [e1]; omega) (by omega) .Read
  rw [this, hmem, rd64_view pages hm.pok hi _ (by rw [h32]; exact hal), h32]


/-- The 4 KiB tag of a canonical address is its page number sign-extended (the converse of `vpn_of_tag`). -/
theorem tag_of_canon (va : UInt64) (hcanon : va.toBitVec = (va.toBitVec.extractLsb 38 0).signExtend 64) :
    (⟨(((va.toBitVec.extractLsb 38 0).extractLsb 38 12).signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12 := by
  have hc : ∀ j, 39 ≤ j → j < 64 → va.toBitVec.getLsbD j = va.toBitVec.getLsbD 38 := by
    intro j hj1 hj2
    have h1 := congrArg (fun v : BitVec 64 => v.getLsbD j) hcanon
    simp only [BitVec.getLsbD_signExtend, BitVec.getLsbD_extractLsb, hj2, decide_true, Bool.true_and,
      show ¬ j < 39 by omega, ite_false, BitVec.msb_eq_getLsbD_last] at h1
    simpa using h1
  apply u64_ext; intro i hi
  show ((((va.toBitVec.extractLsb 38 0).extractLsb 38 12).signExtend 52).setWidth 64).getLsbD i =
    (va >>> 12).toBitVec.getLsbD i
  simp only [UInt64.toBitVec_shiftRight, BitVec.ushiftRight_eq', BitVec.getLsbD_ushiftRight,
    show (UInt64.toBitVec 12 % 64).toNat = 12 from rfl, BitVec.getLsbD_setWidth, BitVec.getLsbD_signExtend,
    BitVec.getLsbD_extractLsb, BitVec.msb_eq_getLsbD_last, hi, decide_true, Bool.true_and]
  by_cases h27 : i < 27
  · simp [h27, show i < 52 by omega, show i ≤ 38 - 12 by omega, show 12 + i ≤ 38 by omega, show 12 + i < 39 by omega]
  · by_cases h52 : i < 52
    · simp [h27, h52]
      rw [hc (12 + i) (by omega) (by omega)]
      rfl
    · simp [h52, BitVec.getLsbD_of_ge va.toBitVec (12 + i) (by omega)]

/-- A 4 KiB entry that does not have the address's tag does not match its page number. -/
theorem small_nomatch (a : Machine) (e' : TLB_Entry) (hl : e'.levelMask = 0#45) (va : UInt64)
    (hcanon : va.toBitVec = (va.toBitVec.extractLsb 38 0).signExtend 64)
    (htag : tagOf a (some e') ≠ va >>> 12) :
    match_TLB_Entry e' (asidOf a) (((va.toBitVec.extractLsb 38 0).extractLsb 38 12).signExtend 45) = false := by
  apply Bool.eq_false_iff.mpr
  intro hmt
  apply htag
  have hmt' := hmt
  unfold match_TLB_Entry at hmt
  rw [hl] at hmt
  simp only [Bool.and_eq_true, beq_iff_eq] at hmt
  obtain ⟨-, hv⟩ := hmt
  have hv' : e'.vpn = ((va.toBitVec.extractLsb 38 0).extractLsb 38 12).signExtend 45 := by
    have hn : ~~~(0#45) = 35184372088831#45 := by decide
    have hb : ∀ i < 45, (35184372088831#45).getLsbD i = true := by decide
    rw [hv, hn]; apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_and, hb i hi, Bool.and_true]
  have hev : entVpn e' = (va.toBitVec.extractLsb 38 0).extractLsb 38 12 := by
    unfold entVpn; rw [hv']; apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, BitVec.getLsbD_signExtend]
    simp only [show i ≤ 26 - 0 by omega, show 0 + i < 45 by omega, show 0 + i < 27 by omega, decide_true,
      Bool.true_and, ite_true, Nat.zero_add, show i < 26 - 0 + 1 by omega, show i < 38 - 12 + 1 by omega,
      show i < 45 by omega]
  have hok : entOK a e' = true := by
    unfold entOK; rw [hl, hev]; simp only [beq_self_eq_true, Bool.true_and]; unfold asidOf at hmt'; exact hmt'
  simp only [tagOf, hok, ite_true, hev]
  exact tag_of_canon va hcanon

/-- `Vector.setIfInBounds` of an element that is already there changes nothing. -/
theorem set_same (v : Vector (Option TLB_Entry) 64) (x : Option TLB_Entry) (h : v[0] = x) :
    v.setIfInBounds 0 x = v := by
  apply Vector.ext; intro j hj
  rw [Vector.getElem_setIfInBounds hj]
  split
  · rename_i h0; subst h0; exact h.symm
  · rfl

theorem mask44_9 : ∀ j < 44, ((1#44 <<< (9 * 1)) - 1#44).getLsbD j = decide (j < 9) := by decide
theorem mask44_18 : ∀ j < 44, ((1#44 <<< (9 * 2)) - 1#44).getLsbD j = decide (j < 18) := by decide
theorem mask45_9 : ∀ j < 45, (0x1FF#45).getLsbD j = decide (j < 9) := by decide
theorem mask45_18 : ∀ j < 45, (0x3FFFF#45).getLsbD j = decide (j < 18) := by decide
theorem lm27_9 : ∀ j < 27, (((1#45 <<< (1 * 9)) - 1#45).truncate 27).getLsbD j = decide (j < 9) := by decide
theorem lm27_18 : ∀ j < 27, (((1#45 <<< (2 * 9)) - 1#45).truncate 27).getLsbD j = decide (j < 18) := by decide
theorem lm44_9 : ∀ j < 44, (((1#45 <<< (1 * 9)) - 1#45).truncate 44).getLsbD j = decide (j < 9) := by decide
theorem lm44_18 : ∀ j < 44, (((1#45 <<< (2 * 9)) - 1#45).truncate 44).getLsbD j = decide (j < 18) := by decide
theorem lm45_9 : (1#45 <<< (1 * 9)) - 1#45 = 0x1FF#45 := by decide
theorem lm45_18 : (1#45 <<< (2 * 9)) - 1#45 = 0x3FFFF#45 := by decide

/-- A superpage entry matches every page number whose bits from `s` up are its own. -/
theorem sp_match (e : TLB_Entry) (asid : BitVec 16) (vpn : BitVec 27) (s : Nat) (hs : s ≤ 26)
    (hlm : ∀ j < 45, e.levelMask.getLsbD j = decide (j < s)) (hasid : e.asid = asid)
    (hvpn : e.vpn = (entVpn e).signExtend 45) (hlow : ∀ j < s, (entVpn e).getLsbD j = false)
    (hvb : ∀ j, s ≤ j → j < 27 → vpn.getLsbD j = (entVpn e).getLsbD j) :
    match_TLB_Entry e asid (vpn.signExtend 45) = true := by
  unfold match_TLB_Entry
  simp only [hasid, beq_self_eq_true, Bool.or_true, Bool.true_and, beq_iff_eq]
  apply BitVec.eq_of_getLsbD_eq; intro j hj
  rw [hvpn, BitVec.getLsbD_and, BitVec.getLsbD_not, hlm j hj, BitVec.getLsbD_signExtend, BitVec.getLsbD_signExtend]
  by_cases hjs : j < s
  · rw [ite_eq_left (by omega : j < 27), hlow j hjs]; simp [hjs]
  · by_cases h27 : j < 27
    · rw [ite_eq_left h27, ite_eq_left h27, hvb j (by omega) h27]; simp [hjs, hj]
    · rw [ite_eq_right h27, ite_eq_right h27, BitVec.msb_eq_getLsbD_last, BitVec.msb_eq_getLsbD_last,
        hvb 26 (by omega) (by omega)]
      simp [hjs, hj]

/-- **A 2 MiB superpage's translation**: Sail's `translate` of a page number in the superpage gives the walk's PPN and
leaves the machine unchanged: on slot 0 a TLB hit, on any other slot (which holds no matching 4 KiB entry) a walk of
the two PTEs `lookSP` read, which puts the same entry back in slot 0. -/
theorem sp1_translate (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages)
    (e : TLB_Entry) (he : a.tlb[0] = some e) (hok : sp1OK a e = true) (vpn : BitVec 27)
    (hvb : ∀ j, 9 ≤ j → j < 27 → vpn.getLsbD j = (entVpn e).getLsbD j)
    (hmiss : ∀ (h : tlb_hash vpn < 64), tlb_hash vpn ≠ 0 → ∀ e', a.tlb[tlb_hash vpn] = some e' →
      match_TLB_Entry e' (asidOf a) (vpn.signExtend 45) = false)
    (hroot : rd64 pages (sp1 a e).ra.toUInt32 &&& (sp1 a e).rm = (sp1 a e).re)
    (hleafm : rd64 pages (sp1 a e).la.toUInt32 = (sp1 a e).lv)
    (ac : AccessType) (pr : Priv) (hperm : hitOK a e ac pr = true) :
    translate a' (_get_Satp64_Asid a.csr.satp) (_get_Satp64_PPN a.csr.satp) vpn ac pr
        (_get_Mstatus_MXR a.csr.mstatus == 1#1) (_get_Mstatus_SUM a.csr.mstatus == 1#1) =
      (.Ok (((PPN_of_PTE e.pte >>> (9 * 1)) <<< (9 * 1)) ||| (vpn.zeroExtend 44 &&& ((1#44 <<< (9 * 1)) - 1#44))),
        a') := by
  have hok' := hok
  unfold sp1OK at hok
  simp only [Bool.and_eq_true, beq_iff_eq, Bool.or_eq_true, Bool.not_eq_true'] at hok
  obtain ⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨hlm, hasid⟩, hvpn⟩, hlow9⟩, hleaf⟩, hppn⟩, hpa⟩, hg⟩, hra⟩, hla⟩, hsmall⟩ := hok
  unfold hitOK at hperm
  simp only [Bool.and_eq_true, Option.isNone_iff_eq_none] at hperm
  obtain ⟨hchk, hupd⟩ := hperm
  have hlow := low_zero _ 9 hlow9
  obtain ⟨-, -, -, -, hpal⟩ := leafOK_parts _ 1 hleaf
  have hplow : ∀ j < 9, (PPN_of_PTE e.pte).getLsbD j = false := low_zero _ 9 hpal
  unfold translate
  have hlk : lookup_TLB a' (_get_Satp64_Asid a.csr.satp) vpn = lookup_TLB a (_get_Satp64_Asid a.csr.satp) vpn := by
    unfold lookup_TLB; rw [hs.tlb]
  rw [hlk]
  by_cases hk : tlb_hash vpn = 0
  · -- slot 0: Sail's TLB hit on the superpage's entry
    have hmt := sp_match e (_get_Satp64_Asid a.csr.satp) vpn 9 (by omega) (by rw [hlm]; exact mask45_9) hasid hvpn
      hlow hvb
    have hl0 : lookup_TLB a (_get_Satp64_Asid a.csr.satp) vpn = some (tlb_hash vpn, e) := by
      unfold lookup_TLB; dsimp only; rw [hk, getElem!_pos a.tlb 0 (by decide), he]; simp only [hmt, ite_true]
    rw [hl0]
    dsimp only
    unfold translate_TLB_hit
    dsimp only
    simp only [hchk, hupd, Bool.not_true, Bool.false_eq_true, ite_false]
    unfold tlb_get_ppn
    rw [hppn, ppn_hit _ vpn 9 (by omega) _ e.levelMask mask44_9 (by rw [hlm]; exact mask45_9) hplow]
  · -- another slot: no matching entry, so a walk
    have hlt : tlb_hash vpn < 64 := by unfold tlb_hash; have := (vpn.extractLsb 5 0).isLt; simpa using this
    have hl0 : lookup_TLB a (_get_Satp64_Asid a.csr.satp) vpn = none := by
      unfold lookup_TLB
      dsimp only
      rw [getElem!_pos a.tlb _ hlt]
      cases h' : a.tlb[tlb_hash vpn] with
      | none => rfl
      | some e' => simp only [show match_TLB_Entry e' (_get_Satp64_Asid a.csr.satp) (vpn.signExtend 45) = false from
          hmiss hlt hk e' h', Bool.false_eq_true, ite_false]
    rw [hl0]
    dsimp only
    unfold translate_TLB_miss
    -- the two PTEs
    simp only [sp1] at hroot hleafm
    generalize hR : rd64 pages (⟨rootA a (entVpn e)⟩ : UInt64).toUInt32 = R at hroot
    have hrd := pte_read a a' pages hm (rootA a (entVpn e)) hra
    rw [hR] at hrd
    unfold rootA at hrd
    rw [← vpn_part vpn (entVpn e) 9 (2 * 9) (by omega) (by omega) hvb] at hrd
    have hpd := pte_read a a' pages hm e.pteAddr hla
    rw [hleafm] at hpd
    rw [hpa] at hpd
    rw [← vpn_part vpn (entVpn e) 9 (1 * 9) (by omega) (by omega) hvb] at hpd
    obtain ⟨hrv, hrn, hrp, hrg⟩ := root_facts a' R (tblOf e) (gOf e.pte) e.global hroot
    rw [walk_2M a' vpn ac pr _ _ _ R.toBitVec e.pte (tblOf e) hrd hrv hrn hrp hpd hleaf hchk]
    dsimp only
    simp only [hupd]
    congr 1
    unfold add_to_TLB
    dsimp only
    have hent : TLB_Entry.mk (_get_Satp64_Asid a.csr.satp)
        ((false || _get_PTE_Flags_G (R.toBitVec.extractLsb 7 0) == 1#1) ||
          _get_PTE_Flags_G (e.pte.extractLsb 7 0) == 1#1)
        ((vpn &&& ~~~(((1#45 <<< (1 * 9)) - 1#45).truncate 27)).signExtend 45)
        ((1#45 <<< (1 * 9)) - 1#45)
        ((((PPN_of_PTE e.pte >>> (9 * 1)) <<< (9 * 1)) ||| (vpn.zeroExtend 44 &&& ((1#44 <<< (9 * 1)) - 1#44))) &&&
          ~~~(((1#45 <<< (1 * 9)) - 1#45).truncate 44))
        e.pte (((tblOf e ++ vpn.extractLsb' (1 * 9) 9) ++ 0#3).zeroExtend 64) = e := by
      show _ = TLB_Entry.mk e.asid e.global e.vpn e.levelMask e.ppn e.pte e.pteAddr
      rw [TLB_Entry.mk.injEq]
      refine ⟨hasid.symm, ?_, ?_, ?_, ?_, rfl, ?_⟩
      · cases hgp : gOf e.pte
        · have h1 := hrg hgp; unfold gOf at hgp; rw [Bool.false_or, h1, hgp, Bool.or_false]
        · have hgl : e.global = true := by
            rcases hg with hg | hg
            · rw [hgp] at hg; cases hg
            · exact hg
          unfold gOf at hgp; rw [hgp, Bool.or_true, hgl]
      · rw [hvpn, vpn_clear vpn _ 9 _ lm27_9 hlow hvb]
      · rw [lm45_9, hlm]
      · rw [hppn, ppn_clear _ vpn 9 _ _ lm44_9 mask44_9 hplow]
      · rw [vpn_part vpn _ 9 (1 * 9) (by omega) (by omega) hvb]; exact hpa.symm
    rw [hent]
    have hh : tlb_hash (vpn &&& ~~~(((1#45 <<< (1 * 9)) - 1#45).truncate 27)) = 0 := by
      rw [vpn_clear vpn _ 9 _ lm27_9 hlow hvb]; exact hash_zero _ 9 (by omega) hlow
    rw [hh, hs.tlb, set_same a.tlb (some e) he]
    rw [← hs.tlb]

/-- **A 1 GiB superpage's translation**: on slot 0 a TLB hit, on any other slot a walk of its one PTE. -/
theorem sp2_translate (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages)
    (e : TLB_Entry) (he : a.tlb[0] = some e) (hok : sp2OK a e = true) (vpn : BitVec 27)
    (hvb : ∀ j, 18 ≤ j → j < 27 → vpn.getLsbD j = (entVpn e).getLsbD j)
    (hmiss : ∀ (h : tlb_hash vpn < 64), tlb_hash vpn ≠ 0 → ∀ e', a.tlb[tlb_hash vpn] = some e' →
      match_TLB_Entry e' (asidOf a) (vpn.signExtend 45) = false)
    (hleafm : rd64 pages (sp2 a e).la.toUInt32 = (sp2 a e).lv)
    (ac : AccessType) (pr : Priv) (hperm : hitOK a e ac pr = true) :
    translate a' (_get_Satp64_Asid a.csr.satp) (_get_Satp64_PPN a.csr.satp) vpn ac pr
        (_get_Mstatus_MXR a.csr.mstatus == 1#1) (_get_Mstatus_SUM a.csr.mstatus == 1#1) =
      (.Ok (((PPN_of_PTE e.pte >>> (9 * 2)) <<< (9 * 2)) ||| (vpn.zeroExtend 44 &&& ((1#44 <<< (9 * 2)) - 1#44))),
        a') := by
  unfold sp2OK at hok
  simp only [Bool.and_eq_true, beq_iff_eq] at hok
  obtain ⟨⟨⟨⟨⟨⟨⟨⟨⟨hlm, hasid⟩, hvpn⟩, hlow18⟩, hleaf⟩, hppn⟩, hpa⟩, hg⟩, hla⟩, hsmall⟩ := hok
  unfold hitOK at hperm
  simp only [Bool.and_eq_true, Option.isNone_iff_eq_none] at hperm
  obtain ⟨hchk, hupd⟩ := hperm
  have hlow := low_zero _ 18 hlow18
  obtain ⟨-, -, -, -, hpal⟩ := leafOK_parts _ 2 hleaf
  have hplow : ∀ j < 18, (PPN_of_PTE e.pte).getLsbD j = false := low_zero _ 18 hpal
  unfold translate
  have hlk : lookup_TLB a' (_get_Satp64_Asid a.csr.satp) vpn = lookup_TLB a (_get_Satp64_Asid a.csr.satp) vpn := by
    unfold lookup_TLB; rw [hs.tlb]
  rw [hlk]
  by_cases hk : tlb_hash vpn = 0
  · have hmt := sp_match e (_get_Satp64_Asid a.csr.satp) vpn 18 (by omega) (by rw [hlm]; exact mask45_18) hasid
      hvpn hlow hvb
    have hl0 : lookup_TLB a (_get_Satp64_Asid a.csr.satp) vpn = some (tlb_hash vpn, e) := by
      unfold lookup_TLB; dsimp only; rw [hk, getElem!_pos a.tlb 0 (by decide), he]; simp only [hmt, ite_true]
    rw [hl0]
    dsimp only
    unfold translate_TLB_hit
    dsimp only
    simp only [hchk, hupd, Bool.not_true, Bool.false_eq_true, ite_false]
    unfold tlb_get_ppn
    rw [hppn, ppn_hit _ vpn 18 (by omega) _ e.levelMask mask44_18 (by rw [hlm]; exact mask45_18) hplow]
  · have hlt : tlb_hash vpn < 64 := by unfold tlb_hash; have := (vpn.extractLsb 5 0).isLt; simpa using this
    have hl0 : lookup_TLB a (_get_Satp64_Asid a.csr.satp) vpn = none := by
      unfold lookup_TLB
      dsimp only
      rw [getElem!_pos a.tlb _ hlt]
      cases h' : a.tlb[tlb_hash vpn] with
      | none => rfl
      | some e' => simp only [show match_TLB_Entry e' (_get_Satp64_Asid a.csr.satp) (vpn.signExtend 45) = false from
          hmiss hlt hk e' h', Bool.false_eq_true, ite_false]
    rw [hl0]
    dsimp only
    unfold translate_TLB_miss
    simp only [sp2] at hleafm
    have hpd := pte_read a a' pages hm e.pteAddr hla
    rw [hleafm, hpa] at hpd
    unfold rootA at hpd
    rw [← vpn_part vpn (entVpn e) 18 (2 * 9) (by omega) (by omega) hvb] at hpd
    rw [walk_1G a' vpn ac pr _ _ _ e.pte hpd hleaf hchk]
    dsimp only
    simp only [hupd]
    congr 1
    unfold add_to_TLB
    dsimp only
    have hent : TLB_Entry.mk (_get_Satp64_Asid a.csr.satp)
        (false || _get_PTE_Flags_G (e.pte.extractLsb 7 0) == 1#1)
        ((vpn &&& ~~~(((1#45 <<< (2 * 9)) - 1#45).truncate 27)).signExtend 45)
        ((1#45 <<< (2 * 9)) - 1#45)
        ((((PPN_of_PTE e.pte >>> (9 * 2)) <<< (9 * 2)) ||| (vpn.zeroExtend 44 &&& ((1#44 <<< (9 * 2)) - 1#44))) &&&
          ~~~(((1#45 <<< (2 * 9)) - 1#45).truncate 44))
        e.pte (((_get_Satp64_PPN a.csr.satp ++ vpn.extractLsb' (2 * 9) 9) ++ 0#3).zeroExtend 64) = e := by
      show _ = TLB_Entry.mk e.asid e.global e.vpn e.levelMask e.ppn e.pte e.pteAddr
      rw [TLB_Entry.mk.injEq]
      refine ⟨hasid.symm, ?_, ?_, ?_, ?_, rfl, ?_⟩
      · rw [hg]; unfold gOf; rw [Bool.false_or]
      · rw [hvpn, vpn_clear vpn _ 18 _ lm27_18 hlow hvb]
      · rw [lm45_18, hlm]
      · rw [hppn, ppn_clear _ vpn 18 _ _ lm44_18 mask44_18 hplow]
      · rw [hpa]; unfold rootA; rw [← vpn_part vpn _ 18 (2 * 9) (by omega) (by omega) hvb]
    rw [hent]
    have hh : tlb_hash (vpn &&& ~~~(((1#45 <<< (2 * 9)) - 1#45).truncate 27)) = 0 := by
      rw [vpn_clear vpn _ 18 _ lm27_18 hlow hvb]; exact hash_zero _ 18 (by omega) hlow
    rw [hh, hs.tlb, set_same a.tlb (some e) he]
    rw [← hs.tlb]

/-- Only slot 0 may hold a superpage entry (`othersSmall`). -/
theorem othersSmall_spec (a : Machine) (h : othersSmall a = true) (k : Nat) (hk : k < 64) (hk0 : k ≠ 0)
    (e' : TLB_Entry) (he' : a.tlb[k] = some e') : e'.levelMask = 0#45 := by
  unfold othersSmall at h
  rw [List.all_eq_true] at h
  have := h ⟨k, hk⟩ (List.mem_finRange _)
  simp only [Fin.getElem_fin] at this
  rw [he'] at this
  simpa [hk0] using this

/-- The page number of a virtual address, as Sail's `translateAddr` takes it. -/
abbrev vpnOf (va : UInt64) : BitVec 27 := (va.toBitVec.extractLsb 38 0).extractLsb 38 12

/-- **A miss of the 4 KiB table** at a canonical address, with no superpage outside slot 0: Sail's slot of the address,
when it is not slot 0, holds no entry that matches its page number. -/
theorem miss_of_tag (a : Machine) (hsmall : othersSmall a = true) (va : UInt64)
    (hcanon : va.toBitVec = (va.toBitVec.extractLsb 38 0).signExtend 64)
    (hmiss : (tagsOf a).uget (slot va) (slot_lt va) ≠ va >>> 12) :
    ∀ (h : tlb_hash (vpnOf va) < 64), tlb_hash (vpnOf va) ≠ 0 → ∀ e', a.tlb[tlb_hash (vpnOf va)] = some e' →
      match_TLB_Entry e' (asidOf a) ((vpnOf va).signExtend 45) = false := by
  intro h hk e' he'
  have hl := othersSmall_spec a hsmall _ h hk e' he'
  apply small_nomatch a e' hl va hcanon
  have ht : (tagsOf a).uget (slot va) (slot_lt va) = tagOf a (a.tlb[(slot va).toNat]'(slot_lt va)) := by
    show (tagsOf a)[(slot va).toNat]'(slot_lt va) = _
    unfold tagsOf; simp [Vector.getElem_ofFn]; rfl
  have hh : tlb_hash (vpnOf va) = (slot va).toNat := hash_of_tag va
  rw [ht] at hmiss
  have : a.tlb[(slot va).toNat]'(slot_lt va) = some e' := by
    have h2 := he'; simp only [hh] at h2; exact h2
  rw [this] at hmiss
  exact hmiss

/-- No superpage kept: `lookSP` gives 0 (no address shifted right by 21 is all ones). -/
theorem lookSP_none (pages : Pages) (bit va : UInt64) : lookSP spNone pages bit va = 0 := by
  unfold lookSP spNone
  have h : ((va >>> 12) >>> 9 == noTag) = false := by
    apply Bool.eq_false_iff.mpr; intro hc
    have h1 := congrArg UInt64.toNat (beq_iff_eq.mp hc)
    rw [UInt64.toNat_shiftRight, UInt64.toNat_shiftRight, show (12 : UInt64).toNat % 64 = 12 from rfl,
      show (9 : UInt64).toNat % 64 = 9 from rfl, Nat.shiftRight_eq_div_pow, Nat.shiftRight_eq_div_pow,
      show noTag.toNat = 2 ^ 64 - 1 from rfl] at h1
    have := va.toNat_lt
    omega
  simp only [h, Bool.false_and, Bool.false_eq_true, ite_false]

theorem off1 : ∀ i < 64, ((0x1FFFFF : UInt64) ||| 0xFFF).toBitVec.getLsbD i = decide (i < 12 + 9) := by decide
theorem off2 : ∀ i < 64, ((0x3FFFFFFF : UInt64) ||| 0xFFF).toBitVec.getLsbD i = decide (i < 12 + 18) := by decide

/-- **A hit of the 2 MiB superpage is Sail's translation**, with the machine unchanged. -/
theorem sp1_trans (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages) (e : TLB_Entry)
    (he : a.tlb[0] = some e) (hok : sp1OK a e = true) (va bit : UInt64) (ac : AccessType)
    (hmode : isBare (translationMode a (effectivePrivilege ac a.csr.mstatus a.priv)) = false)
    (hmiss : (tagsOf a).uget (slot va) (slot_lt va) ≠ va >>> 12)
    (hne : lookSP (sp1 a e) pages bit va ≠ 0)
    (hperm : (baseOf a e &&& bit != 0) = true → hitOK a e ac (effectivePrivilege ac a.csr.mstatus a.priv) = true) :
    translateAddr a' va.toBitVec ac = (.Ok (lookSP (sp1 a e) pages bit va).toBitVec, a') := by
  have hsmall : othersSmall a = true := by
    unfold sp1OK at hok; simp only [Bool.and_eq_true] at hok; exact hok.2
  unfold lookSP at hne ⊢
  split at hne
  · rename_i hc
    rw [ite_eq_left hc]
    simp only [Bool.and_eq_true] at hc
    obtain ⟨⟨⟨htag, hbit⟩, hroot⟩, hleafm⟩ := hc
    have htag' := beq_iff_eq.mp htag
    have hroot' := beq_iff_eq.mp hroot
    have hleafm' := beq_iff_eq.mp hleafm
    simp only [sp1] at htag' hbit
    have hb := sp_tag_bits va (entVpn e) 9 9 rfl htag'
    have hcanon := sp_canon va _ 9 (by omega) hb
    have hvb := sp_vpn_bits va _ 9 hb
    unfold translateAddr
    dsimp only
    rw [hs.mstatus, hs.priv, translationMode_congr hs, hs.satp]
    generalize effectivePrivilege ac a.csr.mstatus a.priv = pr at hmode hperm ⊢
    cases hmd : translationMode a pr with
    | Bare => simp [isBare, hmd] at hmode
    | _ =>
      all_goals
        simp only [← hcanon, bne_self_eq_false, Bool.false_eq_true, ite_false]
        rw [sp1_translate a a' hs pages hm e he hok (vpnOf va) hvb (miss_of_tag a hsmall va hcanon hmiss) hroot'
          hleafm' ac pr (hperm hbit)]
        dsimp only
        have hppn : e.ppn = PPN_of_PTE e.pte := by
          unfold sp1OK at hok; simp only [Bool.and_eq_true, beq_iff_eq] at hok
          exact hok.1.1.1.1.1.2
        have hal : ∀ j < 9, (PPN_of_PTE e.pte).getLsbD j = false := by
          unfold sp1OK at hok; simp only [Bool.and_eq_true, beq_iff_eq] at hok
          exact low_zero _ 9 (leafOK_parts _ 1 hok.1.1.1.1.1.1.2).2.2.2.2
        simp only [sp1, baseOf, hppn]
        rw [sp_pa va (PPN_of_PTE e.pte) 9 (by omega) _ mask44_9 _ _ _ _ off1]
  · exact absurd rfl hne

/-- **A hit of the 1 GiB superpage is Sail's translation**, with the machine unchanged. -/
theorem sp2_trans (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages) (e : TLB_Entry)
    (he : a.tlb[0] = some e) (hok : sp2OK a e = true) (va bit : UInt64) (ac : AccessType)
    (hmode : isBare (translationMode a (effectivePrivilege ac a.csr.mstatus a.priv)) = false)
    (hmiss : (tagsOf a).uget (slot va) (slot_lt va) ≠ va >>> 12)
    (hne : lookSP (sp2 a e) pages bit va ≠ 0)
    (hperm : (baseOf a e &&& bit != 0) = true → hitOK a e ac (effectivePrivilege ac a.csr.mstatus a.priv) = true) :
    translateAddr a' va.toBitVec ac = (.Ok (lookSP (sp2 a e) pages bit va).toBitVec, a') := by
  have hsmall : othersSmall a = true := by
    unfold sp2OK at hok; simp only [Bool.and_eq_true] at hok; exact hok.2
  unfold lookSP at hne ⊢
  split at hne
  · rename_i hc
    rw [ite_eq_left hc]
    simp only [Bool.and_eq_true] at hc
    obtain ⟨⟨⟨htag, hbit⟩, -⟩, hleafm⟩ := hc
    have htag' := beq_iff_eq.mp htag
    have hleafm' := beq_iff_eq.mp hleafm
    simp only [sp2] at htag' hbit
    have hb := sp_tag_bits va (entVpn e) 18 18 rfl htag'
    have hcanon := sp_canon va _ 18 (by omega) hb
    have hvb := sp_vpn_bits va _ 18 hb
    unfold translateAddr
    dsimp only
    rw [hs.mstatus, hs.priv, translationMode_congr hs, hs.satp]
    generalize effectivePrivilege ac a.csr.mstatus a.priv = pr at hmode hperm ⊢
    cases hmd : translationMode a pr with
    | Bare => simp [isBare, hmd] at hmode
    | _ =>
      all_goals
        simp only [← hcanon, bne_self_eq_false, Bool.false_eq_true, ite_false]
        rw [sp2_translate a a' hs pages hm e he hok (vpnOf va) hvb (miss_of_tag a hsmall va hcanon hmiss)
          hleafm' ac pr (hperm hbit)]
        dsimp only
        have hppn : e.ppn = PPN_of_PTE e.pte := by
          unfold sp2OK at hok; simp only [Bool.and_eq_true, beq_iff_eq] at hok
          exact hok.1.1.1.1.2
        have hal : ∀ j < 18, (PPN_of_PTE e.pte).getLsbD j = false := by
          unfold sp2OK at hok; simp only [Bool.and_eq_true, beq_iff_eq] at hok
          exact low_zero _ 18 (leafOK_parts _ 2 hok.1.1.1.1.1.2).2.2.2.2
        simp only [sp2, baseOf, hppn]
        rw [sp_pa va (PPN_of_PTE e.pte) 18 (by omega) _ mask44_18 _ _ _ _ off2]
  · exact absurd rfl hne

/-- **A hit of the software TLB's superpage is Sail's translation**, with the machine unchanged. -/
theorem sp_trans (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages) (va bit : UInt64)
    (ac : AccessType) (hmode : isBare (translationMode a (effectivePrivilege ac a.csr.mstatus a.priv)) = false)
    (hmiss : (tagsOf a).uget (slot va) (slot_lt va) ≠ va >>> 12)
    (hne : lookSP (spOf a) pages bit va ≠ 0)
    (hperm : ∀ e, (baseOf a e &&& bit != 0) = true →
      hitOK a e ac (effectivePrivilege ac a.csr.mstatus a.priv) = true) :
    translateAddr a' va.toBitVec ac = (.Ok (lookSP (spOf a) pages bit va).toBitVec, a') := by
  unfold spOf at hne ⊢
  cases he : a.tlb[0] with
  | none =>
    simp only [he] at hne
    exact absurd (lookSP_none pages bit va) hne
  | some e =>
    simp only [he] at hne ⊢
    by_cases h1 : sp1OK a e = true
    · simp only [h1, ite_true] at hne ⊢
      exact sp1_trans a a' hs pages hm e he h1 va bit ac hmode hmiss hne (hperm e)
    · by_cases h2 : sp2OK a e = true
      · simp only [h1, h2, ite_true, Bool.false_eq_true, ite_false] at hne ⊢
        exact sp2_trans a a' hs pages hm e he h2 va bit ac hmode hmiss hne (hperm e)
      · simp only [h1, h2, Bool.false_eq_true, ite_false] at hne
        exact absurd (lookSP_none pages bit va) hne

/-- **A lookup that gives an address** is a hit of the 4 KiB table (its tag and its bit: `look4`), or a miss of the
4 KiB table's tag and a hit of the superpage. -/
theorem look_cases (tags pas : Vector UInt64 64) (sp : Sp) (pages : Pages) (bit va : UInt64)
    (hne : look tags pas sp pages bit va ≠ 0) :
    (look4 tags pas bit va ≠ 0 ∧ look tags pas sp pages bit va = look4 tags pas bit va) ∨
      (tags.uget (slot va) (slot_lt va) ≠ va >>> 12 ∧ look tags pas sp pages bit va = lookSP sp pages bit va) := by
  by_cases ht : tags.uget (slot va) (slot_lt va) = va >>> 12
  · left
    have heq : look tags pas sp pages bit va = look4 tags pas bit va := by
      unfold look look4; simp only [ht, beq_self_eq_true, ↓reduceIte]
    exact ⟨heq ▸ hne, heq⟩
  · right
    have heq : look tags pas sp pages bit va = lookSP sp pages bit va := by
      unfold look; simp only [beq_iff_eq, ht, ↓reduceIte]
    exact ⟨ht, heq⟩

/-- A hit of the 4 KiB table is `look`'s. -/
theorem look_of_look4 (tags pas : Vector UInt64 64) (sp : Sp) (pages : Pages) (bit va : UInt64)
    (hne : look4 tags pas bit va ≠ 0) : look tags pas sp pages bit va = look4 tags pas bit va := by
  by_cases ht : tags.uget (slot va) (slot_lt va) = va >>> 12
  · unfold look look4; simp only [ht, beq_self_eq_true, ↓reduceIte]
  · unfold look4 at hne; simp only [beq_iff_eq, ht, ↓reduceIte] at hne; exact absurd rfl hne

/-- The permission bits of an entry's base (`baseOf`): the hit checks of a fetch, a read and a write. -/
theorem baseOf_bits (a : Machine) (e : TLB_Entry) :
    (baseOf a e &&& 1 != 0) = hitOK a e .InstructionFetch (privF a) ∧
    (baseOf a e &&& 2 != 0) = hitOK a e .Read (privD a) ∧
    (baseOf a e &&& 4 != 0) = hitOK a e .Write (privD a) := by
  unfold baseOf; exact (flags_and _ (base_low e.ppn) _ _ _).2

/-- **A 4 KiB hit's translation** (`look4` for the bit of the access type `ac`): Sail's, the machine unchanged. -/
theorem look4_ok (a a' : Machine) (hs : SameXl a a') (va bit : UInt64) (ac : AccessType)
    (hmode : isBare (translationMode a (effectivePrivilege ac a.csr.mstatus a.priv)) = false)
    (hbit : ∀ e, (paOf a (some e) &&& bit != 0) = true → entOK a e = true →
      hitOK a e ac (effectivePrivilege ac a.csr.mstatus a.priv) = true)
    (hne : look4 (tagsOf a) (pasOf a) bit va ≠ 0) :
    translateAddr a' va.toBitVec ac = (.Ok (look4 (tagsOf a) (pasOf a) bit va).toBitVec, a') := by
  obtain ⟨e, he, hok, htag, hb, hlook⟩ := look_hit a bit va hne
  have hf := flags_and _ (base_low e.ppn) (hitOK a e .InstructionFetch (privF a)) (hitOK a e .Read (privD a))
    (hitOK a e .Write (privD a))
  have hh := hbit e hb hok
  rw [paOf_some a e hok] at hlook
  rw [hlook, hf.1]
  exact translate_hit a a' hs va e ac he hok htag hh hmode

/-- **A lookup's translation**: when `look` gives an address for the bit of the access type `ac`, it is Sail's, and
the machine is unchanged (a hit of the 4 KiB table, `look4_ok`, or of the superpage, `sp_trans`). -/
theorem look_ok (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages) (va bit : UInt64)
    (ac : AccessType) (hmode : isBare (translationMode a (effectivePrivilege ac a.csr.mstatus a.priv)) = false)
    (hbit4 : ∀ e, (paOf a (some e) &&& bit != 0) = true → entOK a e = true →
      hitOK a e ac (effectivePrivilege ac a.csr.mstatus a.priv) = true)
    (hbitS : ∀ e, (baseOf a e &&& bit != 0) = true →
      hitOK a e ac (effectivePrivilege ac a.csr.mstatus a.priv) = true)
    (hne : look (tagsOf a) (pasOf a) (spOf a) pages bit va ≠ 0) :
    translateAddr a' va.toBitVec ac = (.Ok (look (tagsOf a) (pasOf a) (spOf a) pages bit va).toBitVec, a') := by
  rcases look_cases _ _ _ _ bit va hne with ⟨h4, heq⟩ | ⟨hmiss, heq⟩
  · rw [heq]; exact look4_ok a a' hs va bit ac hmode hbit4 h4
  · rw [heq] at hne ⊢; exact sp_trans a a' hs pages hm va bit ac hmode hmiss hne hbitS

/-- The bit of a read in an entry's base or in a 4 KiB table entry is its read check. -/
theorem bit2_R (a : Machine) :
    (∀ e, (paOf a (some e) &&& 2 != 0) = true → entOK a e = true →
      hitOK a e .Read (effectivePrivilege .Read a.csr.mstatus a.priv) = true) ∧
    (∀ e, (baseOf a e &&& 2 != 0) = true → hitOK a e .Read (effectivePrivilege .Read a.csr.mstatus a.priv) = true) := by
  refine ⟨fun e hb hok => ?_, fun e hb => ?_⟩
  · rw [paOf_some a e hok, (flags_and _ (base_low e.ppn) _ _ _).2.2.1] at hb; exact hb
  · rw [(baseOf_bits a e).2.1] at hb; exact hb

/-- The bit of a write is its write check. -/
theorem bit4_W (a : Machine) :
    (∀ e, (paOf a (some e) &&& 4 != 0) = true → entOK a e = true →
      hitOK a e .Write (effectivePrivilege .Write a.csr.mstatus a.priv) = true) ∧
    (∀ e, (baseOf a e &&& 4 != 0) = true → hitOK a e .Write (effectivePrivilege .Write a.csr.mstatus a.priv) = true) := by
  refine ⟨fun e hb hok => ?_, fun e hb => ?_⟩
  · rw [paOf_some a e hok, (flags_and _ (base_low e.ppn) _ _ _).2.2.2] at hb; rw [effPriv_write]; exact hb
  · rw [(baseOf_bits a e).2.2] at hb; rw [effPriv_write]; exact hb

/-- The bit of a fetch is its fetch check. -/
theorem bit1_F (a : Machine) :
    (∀ e, (paOf a (some e) &&& 1 != 0) = true → entOK a e = true →
      hitOK a e .InstructionFetch (effectivePrivilege .InstructionFetch a.csr.mstatus a.priv) = true) ∧
    (∀ e, (baseOf a e &&& 1 != 0) = true →
      hitOK a e .InstructionFetch (effectivePrivilege .InstructionFetch a.csr.mstatus a.priv) = true) := by
  refine ⟨fun e hb hok => ?_, fun e hb => ?_⟩
  · rw [paOf_some a e hok, (flags_and _ (base_low e.ppn) _ _ _).2.1] at hb; exact hb
  · rw [(baseOf_bits a e).1] at hb; exact hb

/-- **A load's translation on the fast path**: when `xlR` gives an address (not 0), the translation for a read gives
it and leaves the machine unchanged (Bare, a hit of Sail's TLB, or the superpage's walk). -/
theorem xlR_ok (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages) (va : UInt64)
    (hne : xlR (hotOf a) pages va ≠ 0) :
    translateAddr a' va.toBitVec .Read = (.Ok (xlR (hotOf a) pages va).toBitVec, a') := by
  unfold xlR at hne ⊢
  simp only [hotOf] at hne ⊢
  by_cases hb : bareDOf a = true
  · simp only [hb, ite_true]; exact bareD_ok a a' hs hb _ _ (.inl rfl)
  · simp only [hb, Bool.false_eq_true, ite_false] at hne ⊢
    exact look_ok a a' hs pages hm va 2 .Read (bareD_false a hb) (bit2_R a).1 (bit2_R a).2 hne

/-- **A store's translation on the fast path**: when `xlW` gives an address, the translation for a write gives it
and leaves the machine unchanged. -/
theorem xlW_ok (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages) (va : UInt64)
    (hne : xlW (hotOf a) pages va ≠ 0) :
    translateAddr a' va.toBitVec .Write = (.Ok (xlW (hotOf a) pages va).toBitVec, a') := by
  unfold xlW at hne ⊢
  simp only [hotOf] at hne ⊢
  by_cases hb : bareDOf a = true
  · simp only [hb, ite_true]; exact bareD_ok a a' hs hb _ _ (.inr rfl)
  · simp only [hb, Bool.false_eq_true, ite_false] at hne ⊢
    have hmd := bareD_false a hb
    rw [← effPriv_write] at hmd
    exact look_ok a a' hs pages hm va 4 .Write hmd (bit4_W a).1 (bit4_W a).2 hne

/-- **A fetch's translation on the fast path**: when `xlF` gives an address, the translation for a fetch gives it
and leaves the machine unchanged. -/
theorem xlF_ok (a a' : Machine) (hs : SameXl a a') (pages : Pages) (hm : SameMem a a' pages) (va : UInt64)
    (hne : xlF (hotOf a) pages va ≠ 0) :
    translateAddr a' va.toBitVec .InstructionFetch = (.Ok (xlF (hotOf a) pages va).toBitVec, a') := by
  unfold xlF at hne ⊢
  simp only [hotOf] at hne ⊢
  by_cases hb : bareFOf a = true
  · simp only [hb, ite_true]; exact bareF_ok a a' hs hb _
  · simp only [hb, Bool.false_eq_true, ite_false] at hne ⊢
    exact look_ok a a' hs pages hm va 1 .InstructionFetch (bareF_false a hb) (bit1_F a).1 (bit1_F a).2 hne

/-- **A fetch's translation without the superpage** (`xlF4`, the block dispatch's): when it gives an address, so does
`xlF`, the same one: a hit of the 4 KiB table is `look`'s first branch. -/
theorem xlF_of_xlF4 (hh : Hot) (pages : Pages) (va : UInt64) (hne : xlF4 hh va ≠ 0) : xlF hh pages va = xlF4 hh va := by
  unfold xlF4 at hne ⊢
  unfold xlF
  split
  · rfl
  · rename_i hb
    simp only [hb, Bool.false_eq_true, ↓reduceIte] at hne
    exact look_of_look4 _ _ _ _ _ _ hne

theorem and3_mod4_64 (pc : UInt64) (h : pc &&& 3 = 0) : pc.toNat % 4 = 0 := by
  have := congrArg UInt64.toNat h
  rw [UInt64.toNat_and] at this
  have e : (3 : UInt64).toNat = 2 ^ 2 - 1 := rfl
  rw [e, Nat.and_two_pow_sub_one_eq_mod] at this
  exact this

theorem add2_toNat (pc : UInt64) (h : pc &&& 3 = 0) : (pc + 2).toNat = pc.toNat + 2 := by
  have h4 := and3_mod4_64 pc h
  have hl := pc.toNat_lt
  rw [UInt64.toNat_add, show (2 : UInt64).toNat = 2 from rfl]
  exact Nat.mod_eq_of_lt (by omega)

theorem shr12_add2 (pc : UInt64) (h : pc &&& 3 = 0) : (pc + 2) >>> 12 = pc >>> 12 := by
  apply UInt64.toNat_inj.mp
  have h4 := and3_mod4_64 pc h
  rw [UInt64.toNat_shiftRight, UInt64.toNat_shiftRight, add2_toNat pc h, show (12 : UInt64).toNat % 64 = 12 from rfl,
    Nat.shiftRight_eq_div_pow, Nat.shiftRight_eq_div_pow]
  omega

theorem or_low (U y : Nat) (hU : U % 4096 = 0) (hy : y < 4096) : U ||| y = U + y := by
  have e : U = (U / 4096) <<< 12 := by rw [Nat.shiftLeft_eq]; omega
  rw [e, ← Nat.shiftLeft_add_eq_or_of_lt (show y < 2 ^ 12 by omega)]

theorem mask_mod (u : UInt64) : (u &&& 0xFFFFFFFFFFFFF000).toNat % 4096 = 0 := by
  rw [UInt64.toNat_and, show (4096 : Nat) = 2 ^ 12 from rfl, ← Nat.and_two_pow_sub_one_eq_mod, Nat.and_assoc]
  have e : ((0xFFFFFFFFFFFFF000 : UInt64).toNat &&& (2 ^ 12 - 1)) = 0 := by decide
  rw [e, Nat.and_zero]

theorem low_toNat (v : UInt64) : (v &&& 0xFFF).toNat = v.toNat % 4096 := by
  rw [UInt64.toNat_and, show (0xFFF : UInt64).toNat = 2 ^ 12 - 1 from rfl, Nat.and_two_pow_sub_one_eq_mod]

theorem page_add2 (u pc : UInt64) (h : pc &&& 3 = 0) :
    (u &&& 0xFFFFFFFFFFFFF000) ||| ((pc + 2) &&& 0xFFF) = ((u &&& 0xFFFFFFFFFFFFF000) ||| (pc &&& 0xFFF)) + 2 := by
  apply UInt64.toNat_inj.mp
  have h4 := and3_mod4_64 pc h
  have hm := mask_mod u
  have hl := (u &&& 0xFFFFFFFFFFFFF000).toNat_lt
  rw [UInt64.toNat_add, UInt64.toNat_or, UInt64.toNat_or, low_toNat, low_toNat, add2_toNat pc h,
    show (2 : UInt64).toNat = 2 from rfl, or_low _ _ hm (by omega), or_low _ _ hm (by omega)]
  omega

theorem or2_low (u : UInt64) (h : u &&& 2 = 0) : u ||| 2 = u + 2 := by
  apply UInt64.toBitVec_inj.mp
  rw [UInt64.toBitVec_or, UInt64.toBitVec_add]
  have h2 := congrArg UInt64.toBitVec h
  rw [UInt64.toBitVec_and] at h2
  exact (BitVec.add_eq_or_of_and_eq_zero _ _ h2).symm

theorem bit1_and3 (pc : UInt64) (h : pc &&& 3 = 0) : pc.toBitVec.getLsbD 1 = false := by
  have := congrArg (fun u : UInt64 => u.toBitVec.getLsbD 1) h
  simp only [UInt64.toBitVec_and, BitVec.getLsbD_and] at this
  have t : (3 : UInt64).toBitVec.getLsbD 1 = true := by decide
  rw [t] at this; simpa using this

theorem bit1_and3' (pc : UInt64) (h : pc &&& 3 = 0) : pc.toBitVec[1] = false := by
  have := bit1_and3 pc h; simpa using this

theorem bit_two (i : Nat) (hi : i < 64) : (2 : UInt64).toBitVec.getLsbD i = decide (i = 1) := by
  have t : ∀ i < 64, (2 : UInt64).toBitVec.getLsbD i = decide (i = 1) := by decide
  exact t i hi

theorem add2_or (pc : UInt64) (h : pc &&& 3 = 0) : pc + 2 = pc ||| 2 := by
  rw [or2_low]
  apply u64_ext; intro i hi
  simp only [UInt64.toBitVec_and, BitVec.getLsbD_and, bit_two i hi, UInt64.toBitVec_zero, BitVec.getLsbD_zero]
  by_cases h1 : i = 1
  · subst h1; simp [bit1_and3' pc h]
  · simp [h1]

/-- The superpage's lookup of `pc + 2`, for a 4-aligned `pc` whose lookup gives an address: that address plus 2. -/
theorem lookSP_add2 (s : Sp) (pages : Pages) (bit pc : UInt64) (h : pc &&& 3 = 0) (hne : lookSP s pages bit pc ≠ 0) :
    lookSP s pages bit (pc + 2) = lookSP s pages bit pc + 2 := by
  unfold lookSP at hne ⊢
  rw [shr12_add2 pc h]
  split
  · have ho : (s.off ||| 0xFFF).toBitVec.getLsbD 1 = true := by
      simp only [UInt64.toBitVec_or, BitVec.getLsbD_or]
      have t : (0xFFF : UInt64).toBitVec.getLsbD 1 = true := by decide
      rw [t, Bool.or_true]
    have hp1 := bit1_and3 pc h
    rw [add2_or pc h, ← or2_low]
    · apply u64_ext; intro i hi
      simp only [UInt64.toBitVec_or, UInt64.toBitVec_and, BitVec.getLsbD_or, BitVec.getLsbD_and, bit_two i hi]
      by_cases h1 : i = 1
      · subst h1; simp [ho]
      · simp [h1]
    · apply u64_ext; intro i hi
      simp only [UInt64.toBitVec_or, UInt64.toBitVec_and, UInt64.toBitVec_not, BitVec.getLsbD_or, BitVec.getLsbD_and,
        BitVec.getLsbD_not, bit_two i hi, UInt64.toBitVec_zero, BitVec.getLsbD_zero]
      by_cases h1 : i = 1
      · subst h1; simp [ho, bit1_and3' pc h]
      · simp [h1]
  · exact absurd (by simp_all) hne

/-- **The second parcel of a fetch**: at a 4-aligned pc, `pc + 2` is in the same page, so a lookup that gives an
address for `pc` gives that address plus 2 for `pc + 2` (the 4 KiB table's slot and tag are the same; so is the
superpage's test). -/
theorem look_add2 (tags pas : Vector UInt64 64) (sp : Sp) (pages : Pages) (bit pc : UInt64) (h : pc &&& 3 = 0)
    (hne : look tags pas sp pages bit pc ≠ 0) :
    look tags pas sp pages bit (pc + 2) = look tags pas sp pages bit pc + 2 := by
  unfold look at hne ⊢
  have hs : slot (pc + 2) = slot pc := by unfold slot; rw [shr12_add2 pc h]
  simp only [hs, shr12_add2 pc h]
  split
  · split
    · exact page_add2 _ pc h
    · exact absurd (by simp_all) hne
  · rename_i ht
    simp only [ht, ite_false] at hne
    exact lookSP_add2 sp pages bit pc h hne

theorem xlF_add2 (hh : Hot) (pages : Pages) (pc : UInt64) (h : pc &&& 3 = 0) (hne : xlF hh pages pc ≠ 0) :
    xlF hh pages (pc + 2) = xlF hh pages pc + 2 := by
  unfold xlF at hne ⊢
  split
  · rfl
  · rename_i hb
    simp only [hb, Bool.false_eq_true, ite_false] at hne
    exact look_add2 _ _ _ _ 1 pc h hne

/-! ## On a state with the invariant -/

/-- The view agrees with `K.a` on what translation reads. -/
theorem sameXl_view (m : M) : SameXl m.k.a (view m).1 := ⟨rfl, rfl, rfl, rfl⟩

/-- The view's memory is the state's pages (what the superpage's walk reads). -/
theorem sameMem_view (m : M) (h : Inv m) : SameMem m.k.a (view m).1 m.pages := ⟨h.pages, ⟨_, rfl⟩, rfl⟩

/-- A plain RAM address is not 0. -/
theorem ramOK_ne (hh : Hot) (pa mask : UInt64) (h : ramOK hh pa mask = true) : pa ≠ 0 := by
  intro h0
  subst h0
  unfold ramOK at h
  simp only [Bool.and_eq_true, decide_eq_true_eq] at h
  have := UInt64.le_iff_toNat_le.mp h.1.1.2
  simp at this

/-- **A load's translation**, on any machine that agrees with the state's `K.a` (the view, or the machine a term runs
on) and whose memory is `pages`: the fast path's address, and no change. -/
theorem xlR_trans (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64) (hne : xlR m.k.hot pages va ≠ 0) :
    translateAddr a' va.toBitVec .Read = (.Ok (xlR m.k.hot pages va).toBitVec, a') := by
  rw [h.hot] at hne ⊢; exact xlR_ok _ _ hs pages hm va hne

/-- **A store's translation**, on any machine that agrees with the state's `K.a`. -/
theorem xlW_trans (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64) (hne : xlW m.k.hot pages va ≠ 0) :
    translateAddr a' va.toBitVec .Write = (.Ok (xlW m.k.hot pages va).toBitVec, a') := by
  rw [h.hot] at hne ⊢; exact xlW_ok _ _ hs pages hm va hne

/-- **A fetch's translation**, on any machine that agrees with the state's `K.a`. -/
theorem xlF_trans (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64) (hne : xlF m.k.hot pages va ≠ 0) :
    translateAddr a' va.toBitVec .InstructionFetch = (.Ok (xlF m.k.hot pages va).toBitVec, a') := by
  rw [h.hot] at hne ⊢; exact xlF_ok _ _ hs pages hm va hne

/-- The TLB fill of a load's translation (the loads' `xlatRCsr` write) changes nothing. -/
theorem xlatFill_R (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64) (hne : xlR m.k.hot pages va ≠ 0) :
    xlatFill a' va.toBitVec .Read = a' := by
  unfold xlatFill; rw [xlR_trans m h a' hs pages hm va hne]

/-- The physical address of a load's translation. -/
theorem xlatPA_R (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64) (hne : xlR m.k.hot pages va ≠ 0) :
    xlatPA a' va.toBitVec .Read = .Ok (xlR m.k.hot pages va).toBitVec := by
  unfold xlatPA; rw [xlR_trans m h a' hs pages hm va hne]

/-- The TLB fill of a store's translation changes nothing. -/
theorem xlatFill_W (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64) (hne : xlW m.k.hot pages va ≠ 0) :
    xlatFill a' va.toBitVec .Write = a' := by
  unfold xlatFill; rw [xlW_trans m h a' hs pages hm va hne]

/-- The physical address of a store's translation. -/
theorem xlatPA_W (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64) (hne : xlW m.k.hot pages va ≠ 0) :
    xlatPA a' va.toBitVec .Write = .Ok (xlW m.k.hot pages va).toBitVec := by
  unfold xlatPA; rw [xlW_trans m h a' hs pages hm va hne]

/-- **A fetch's second parcel** translates to the first parcel's address plus 2, the machine unchanged. -/
theorem xlF_trans2 (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (pc : UInt64) (hal : pc &&& 3 = 0)
    (hr : ramOK m.k.hot (xlF m.k.hot pages pc) 3 = true) :
    translateAddr a' (pc + 2).toBitVec .InstructionFetch = (.Ok (xlF m.k.hot pages pc + 2).toBitVec, a') := by
  have hne := ramOK_ne _ _ _ hr
  have h2 := xlF_add2 m.k.hot pages pc hal hne
  have hne2 : xlF m.k.hot pages (pc + 2) ≠ 0 := by
    rw [h2]
    unfold ramOK at hr
    simp only [Bool.and_eq_true, decide_eq_true_eq] at hr
    have h1 : (xlF m.k.hot pages pc).toNat < 4294967296 := UInt64.lt_iff_toNat_lt.mp hr.1.2
    intro h0
    have h3 := congrArg UInt64.toNat h0
    rw [UInt64.toNat_add, show (2 : UInt64).toNat = 2 from rfl, Nat.mod_eq_of_lt (by omega)] at h3
    simp at h3
  rw [xlF_trans m h a' hs pages hm _ hne2, h2]

end LIFTRV64Sail.Fast_Arch_Proof
