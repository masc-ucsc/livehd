/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: translation on the fast path

The fast path translates every fetch, load and store with `xlF`, `xlR`, `xlW` (`Fast_Engine/State.lean`): the address
itself when the access is not translated (the flags `bareF`, `bareD`), else a lookup of the software TLB
(`Fast_Engine/Tlb.lean`), which gives 0 on a miss. This module proves that **whenever the fast path's translation
gives an address (not 0), it is `RV64_Arch_Model`'s translation, and the machine is unchanged**: Sail's `translateAddr`
gives the same physical address and fills nothing (`xlR_ok`, `xlW_ok`, `xlF_ok`, and their forms on a state with the
invariant, `xlR_trans`, `xlW_trans`, `xlF_trans`; the Bare cases alone: `bareD_ok`, `bareF_ok`). The proof:
- a lookup that gives an address is a hit (`look_hit`): Sail's slot holds an entry the table keeps (`entOK`), its tag
  is the address's page number, and its permission bit is set;
- the tag's equality makes the address canonical for Sv39 (`canon_of_tag`), gives the entry's page number
  (`vpn_of_tag`), and Sail's slot (`hash_of_tag`);
- the entry's permission bits are Sail's hit checks (`paOf_some`, `flags_and`): `check_PTE_permission` passes and no
  A/D update is needed;
- so Sail's lookup finds the entry and its hit path gives the entry's page with the address's offset, and the TLB is
  not touched (`translate_hit`).
The machine the translation runs on may be any machine that agrees with `K.a` on `mstatus`, `satp`, the privilege
and the TLB (`SameXl`): the view, or the machine an instruction's term runs on. Also: the TLB fill of such a
translation changes nothing (`xlatFill_R`, `xlatFill_W`), and a fetch's second parcel (`pc + 2`, same page)
translates to the first parcel's address plus 2 (`xlF_add2`).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Slow

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV RV64_Arch_Model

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
theorem look_hit (a : Machine) (bit va : UInt64) (hne : look (tagsOf a) (pasOf a) bit va ≠ 0) :
    ∃ e, a.tlb[(slot va).toNat]'(slot_lt va) = some e ∧ entOK a e = true ∧
      (⟨((entVpn e).signExtend 52).setWidth 64⟩ : UInt64) = va >>> 12 ∧
      (paOf a (some e) &&& bit != 0) = true ∧
      look (tagsOf a) (pasOf a) bit va = (paOf a (some e) &&& 0xFFFFFFFFFFFFF000) ||| (va &&& 0xFFF) := by
  unfold look at hne ⊢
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

/-- **A load's translation on the fast path**: when `xlR` gives an address (not 0), the translation for a read gives
it and leaves the machine unchanged (Bare, or a hit of Sail's TLB). -/
theorem xlR_ok (a a' : Machine) (hs : SameXl a a') (va : UInt64) (hne : xlR (hotOf a) va ≠ 0) :
    translateAddr a' va.toBitVec .Read = (.Ok (xlR (hotOf a) va).toBitVec, a') := by
  unfold xlR at hne ⊢
  simp only [hotOf] at hne ⊢
  by_cases hb : bareDOf a = true
  · simp only [hb, ite_true]; exact bareD_ok a a' hs hb _ _ (.inl rfl)
  · simp only [hb, Bool.false_eq_true, ite_false] at hne ⊢
    obtain ⟨e, he, hok, htag, hbit, hlook⟩ := look_hit a 2 va hne
    have hf := flags_and _ (base_low e.ppn) (hitOK a e .InstructionFetch (privF a)) (hitOK a e .Read (privD a))
      (hitOK a e .Write (privD a))
    rw [paOf_some a e hok] at hbit hlook
    rw [hf.2.2.1] at hbit
    rw [hlook, hf.1]
    exact translate_hit a a' hs va e .Read he hok htag hbit (bareD_false a hb)

/-- **A store's translation on the fast path**: when `xlW` gives an address, the translation for a write gives it
and leaves the machine unchanged. -/
theorem xlW_ok (a a' : Machine) (hs : SameXl a a') (va : UInt64) (hne : xlW (hotOf a) va ≠ 0) :
    translateAddr a' va.toBitVec .Write = (.Ok (xlW (hotOf a) va).toBitVec, a') := by
  unfold xlW at hne ⊢
  simp only [hotOf] at hne ⊢
  by_cases hb : bareDOf a = true
  · simp only [hb, ite_true]; exact bareD_ok a a' hs hb _ _ (.inr rfl)
  · simp only [hb, Bool.false_eq_true, ite_false] at hne ⊢
    obtain ⟨e, he, hok, htag, hbit, hlook⟩ := look_hit a 4 va hne
    have hf := flags_and _ (base_low e.ppn) (hitOK a e .InstructionFetch (privF a)) (hitOK a e .Read (privD a))
      (hitOK a e .Write (privD a))
    rw [paOf_some a e hok] at hbit hlook
    rw [hf.2.2.2] at hbit
    rw [hlook, hf.1]
    have hbit' : hitOK a e .Write (effectivePrivilege .Write a.csr.mstatus a.priv) = true := by
      rw [effPriv_write]; exact hbit
    have hm := bareD_false a hb
    rw [← effPriv_write] at hm
    exact translate_hit a a' hs va e .Write he hok htag hbit' hm

/-- **A fetch's translation on the fast path**: when `xlF` gives an address, the translation for a fetch gives it
and leaves the machine unchanged. -/
theorem xlF_ok (a a' : Machine) (hs : SameXl a a') (va : UInt64) (hne : xlF (hotOf a) va ≠ 0) :
    translateAddr a' va.toBitVec .InstructionFetch = (.Ok (xlF (hotOf a) va).toBitVec, a') := by
  unfold xlF at hne ⊢
  simp only [hotOf] at hne ⊢
  by_cases hb : bareFOf a = true
  · simp only [hb, ite_true]; exact bareF_ok a a' hs hb _
  · simp only [hb, Bool.false_eq_true, ite_false] at hne ⊢
    obtain ⟨e, he, hok, htag, hbit, hlook⟩ := look_hit a 1 va hne
    have hf := flags_and _ (base_low e.ppn) (hitOK a e .InstructionFetch (privF a)) (hitOK a e .Read (privD a))
      (hitOK a e .Write (privD a))
    rw [paOf_some a e hok] at hbit hlook
    rw [hf.2.1] at hbit
    rw [hlook, hf.1]
    exact translate_hit a a' hs va e .InstructionFetch he hok htag hbit (bareF_false a hb)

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

/-- **The second parcel of a fetch**: at a 4-aligned pc, `pc + 2` is in the same page, so a lookup that gives an
address for `pc` gives that address plus 2 for `pc + 2`. -/
theorem look_add2 (tags pas : Vector UInt64 64) (bit pc : UInt64) (h : pc &&& 3 = 0) (hne : look tags pas bit pc ≠ 0) :
    look tags pas bit (pc + 2) = look tags pas bit pc + 2 := by
  unfold look at hne ⊢
  have hs : slot (pc + 2) = slot pc := by unfold slot; rw [shr12_add2 pc h]
  simp only [hs, shr12_add2 pc h]
  split
  · split
    · exact page_add2 _ pc h
    · exact absurd (by simp_all) hne
  · exact absurd (by simp_all) hne

theorem xlF_add2 (hh : Hot) (pc : UInt64) (h : pc &&& 3 = 0) (hne : xlF hh pc ≠ 0) : xlF hh (pc + 2) = xlF hh pc + 2 := by
  unfold xlF at hne ⊢
  split
  · rfl
  · rename_i hb
    simp only [hb, Bool.false_eq_true, ite_false] at hne
    exact look_add2 _ _ 1 pc h hne

/-! ## On a state with the invariant -/

/-- The view agrees with `K.a` on what translation reads. -/
theorem sameXl_view (m : M) : SameXl m.k.a (view m).1 := ⟨rfl, rfl, rfl, rfl⟩

/-- A plain RAM address is not 0. -/
theorem ramOK_ne (hh : Hot) (pa mask : UInt64) (h : ramOK hh pa mask = true) : pa ≠ 0 := by
  intro h0
  subst h0
  unfold ramOK at h
  simp only [Bool.and_eq_true, decide_eq_true_eq] at h
  have := UInt64.le_iff_toNat_le.mp h.1.1.2
  simp at this

/-- **A load's translation**, on any machine that agrees with the state's `K.a` (the view, or the machine a term runs
on): the fast path's address, and no change. -/
theorem xlR_trans (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (va : UInt64)
    (hne : xlR m.k.hot va ≠ 0) :
    translateAddr a' va.toBitVec .Read = (.Ok (xlR m.k.hot va).toBitVec, a') := by
  rw [h.hot] at hne ⊢; exact xlR_ok _ _ hs va hne

/-- **A store's translation**, on any machine that agrees with the state's `K.a`. -/
theorem xlW_trans (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (va : UInt64)
    (hne : xlW m.k.hot va ≠ 0) :
    translateAddr a' va.toBitVec .Write = (.Ok (xlW m.k.hot va).toBitVec, a') := by
  rw [h.hot] at hne ⊢; exact xlW_ok _ _ hs va hne

/-- **A fetch's translation**, on any machine that agrees with the state's `K.a`. -/
theorem xlF_trans (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (va : UInt64)
    (hne : xlF m.k.hot va ≠ 0) :
    translateAddr a' va.toBitVec .InstructionFetch = (.Ok (xlF m.k.hot va).toBitVec, a') := by
  rw [h.hot] at hne ⊢; exact xlF_ok _ _ hs va hne

/-- The TLB fill of a load's translation (the loads' `xlatRCsr` write) changes nothing. -/
theorem xlatFill_R (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (va : UInt64)
    (hne : xlR m.k.hot va ≠ 0) : xlatFill a' va.toBitVec .Read = a' := by
  unfold xlatFill; rw [xlR_trans m h a' hs va hne]

/-- The physical address of a load's translation. -/
theorem xlatPA_R (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (va : UInt64)
    (hne : xlR m.k.hot va ≠ 0) : xlatPA a' va.toBitVec .Read = .Ok (xlR m.k.hot va).toBitVec := by
  unfold xlatPA; rw [xlR_trans m h a' hs va hne]

/-- The TLB fill of a store's translation changes nothing. -/
theorem xlatFill_W (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (va : UInt64)
    (hne : xlW m.k.hot va ≠ 0) : xlatFill a' va.toBitVec .Write = a' := by
  unfold xlatFill; rw [xlW_trans m h a' hs va hne]

/-- The physical address of a store's translation. -/
theorem xlatPA_W (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (va : UInt64)
    (hne : xlW m.k.hot va ≠ 0) : xlatPA a' va.toBitVec .Write = .Ok (xlW m.k.hot va).toBitVec := by
  unfold xlatPA; rw [xlW_trans m h a' hs va hne]

/-- **A fetch's second parcel** translates to the first parcel's address plus 2, the machine unchanged. -/
theorem xlF_trans2 (m : M) (h : Inv m) (a' : Machine) (hs : SameXl m.k.a a') (pc : UInt64) (hal : pc &&& 3 = 0)
    (hr : ramOK m.k.hot (xlF m.k.hot pc) 3 = true) :
    translateAddr a' (pc + 2).toBitVec .InstructionFetch = (.Ok (xlF m.k.hot pc + 2).toBitVec, a') := by
  have hne := ramOK_ne _ _ _ hr
  have h2 := xlF_add2 m.k.hot pc hal hne
  have hne2 : xlF m.k.hot (pc + 2) ≠ 0 := by
    rw [h2]
    unfold ramOK at hr
    simp only [Bool.and_eq_true, decide_eq_true_eq] at hr
    have h1 : (xlF m.k.hot pc).toNat < 4294967296 := UInt64.lt_iff_toNat_lt.mp hr.1.2
    intro h0
    have h3 := congrArg UInt64.toNat h0
    rw [UInt64.toNat_add, show (2 : UInt64).toNat = 2 from rfl, Nat.mod_eq_of_lt (by omega)] at h3
    simp at h3
  rw [xlF_trans m h a' hs _ hne2, h2]

end LIFTRV64Sail.Fast_Arch_Proof
