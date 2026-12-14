/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: a translation twice, and `XlatOK` in Sv39

What the reading's `XlatOK` asks of a data access's translation, proved for every translation mode the bridge covers
(`XlatW`: Bare, or Sv39 with every PTE the walk may read in RAM outside the windows), from `Rel.translateAddr_eq`
(`Xlat.lean`) and facts of `Arch_Model`'s side alone:
- translation reads only the machine's memory, HTIF, CSRs, privilege and TLB (`pt_walk_congr`, `translate_congr`,
  `translateAddr_congr`) and changes only the TLB (`translate_frame`, `translateAddr_frame`);
- **a second translation after the TLB fill gives the same result and the same machine** (`translateAddr_idem`, from
  `translate_idem`): a TLB hit fills nothing; a miss fills the walk's leaf, which the second lookup finds (its slot
  is the page number's, `match_fill`, and its page number with the virtual page number's low bits put back is the
  walk's, `ppn_fill`, from `walk_ok_spec`), or, for a superpage whose slot differs, the second walk is the first and
  fills the same entry again (`setIfInBounds_twice`);
- the page offset is kept (`xlat_offset`);
- `Rel.fill` (Sail's state after the fill holds `Arch_Model`'s machine after it) and `Rel.xlatOK`;
- **an AMO's read and write after its `ReadWrite` translation**: on the machine after a successful translation for one
  access type and its fill, a translation for another type whose PTE check the first's implies (`AccSub`: `Read` and
  `Write` after `ReadWrite`) gives the same physical address and fills nothing more (`translateAddr_sub`,
  `translateAddr_rw_fill`; the walk with the weaker check finds the same leaf, `pt_walk_sub`; a TLB hit's checks pass,
  `hit_sub`); under `Rel`, Sail's AMO translation is `AmoXlat` (`Rel.amoXlat`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Xlat

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000
set_option maxRecDepth 8000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-- The TLB lookup or walk changes only the TLB. -/
theorem translate_frame (m : Arch_Model.Machine) (asid : BitVec 16) (base : BitVec 44) (vpn : BitVec 27)
    (ac : Arch_Model.AccessType) (p : LIFTRV.Priv) (mxr sum : Bool) (r : Arch_Model.Result (BitVec 44) Arch_Model.PTW_Error)
    (m' : Arch_Model.Machine) (h : Arch_Model.translate m asid base vpn ac p mxr sum = (r, m')) :
    ∃ t, m' = { m with tlb := t } := by
  unfold Arch_Model.translate Arch_Model.translate_TLB_miss Arch_Model.add_to_TLB at h
  repeat' split at h
  all_goals (simp only [Prod.mk.injEq] at h; obtain ⟨-, rfl⟩ := h; first | exact ⟨m.tlb, rfl⟩ | exact ⟨_, rfl⟩)

/-- A translation changes only the TLB. -/
theorem translateAddr_frame (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    ∃ t, (Arch_Model.translateAddr m v ac).2 = { m with tlb := t } := by
  unfold Arch_Model.translateAddr
  dsimp only
  split
  · exact ⟨m.tlb, rfl⟩
  · split
    · exact ⟨m.tlb, rfl⟩
    · split <;> (rename_i heq; obtain ⟨t, rfl⟩ := translate_frame _ _ _ _ _ _ _ _ _ _ heq; exact ⟨t, rfl⟩)


/-- Two machines with the same memory, HTIF and CSRs. -/
structure SameMHC (m m' : Arch_Model.Machine) : Prop where
  mem : m'.mem = m.mem
  htif : m'.htif = m.htif
  csr : m'.csr = m.csr

theorem mem_read_congr {m m' : Arch_Model.Machine} (h : SameMHC m m') (t : Arch_Model.AccessType) (p : BitVec 64)
    (n : Nat) : Arch_Model.mem_read m' t p n = Arch_Model.mem_read m t p n := by
  obtain ⟨h1, h2, h3⟩ := h
  cases m'
  simp only at h1 h2 h3
  subst h1 h2 h3
  rfl

theorem pte_is_invalid_congr {m m' : Arch_Model.Machine} (h : SameMHC m m') (f : BitVec 8) (e : BitVec 10) :
    Arch_Model.pte_is_invalid m' f e = Arch_Model.pte_is_invalid m f e := by
  obtain ⟨h1, h2, h3⟩ := h
  cases m'
  simp only at h1 h2 h3
  subst h1 h2 h3
  rfl

theorem pt_walk_congr {m m' : Arch_Model.Machine} (h : SameMHC m m') (vpn : BitVec 27) (ac : Arch_Model.AccessType)
    (p : LIFTRV.Priv) (mxr sum : Bool) : ∀ (level : Nat) (base : BitVec 44) (g : Bool),
    Arch_Model.pt_walk m' vpn ac p mxr sum base level g = Arch_Model.pt_walk m vpn ac p mxr sum base level g := by
  intro level
  induction level with
  | zero =>
    intro base g
    rw [Arch_Model.pt_walk, Arch_Model.pt_walk]
    simp only [mem_read_congr h, pte_is_invalid_congr h]
  | succ l ih =>
    intro base g
    rw [Arch_Model.pt_walk, Arch_Model.pt_walk]
    simp only [mem_read_congr h, pte_is_invalid_congr h, ih]

/-- The machine fields translation reads: memory, HTIF, CSRs, privilege, TLB. -/
structure SameX (m m' : Arch_Model.Machine) : Prop where
  mhc : SameMHC m m'
  priv : m'.priv = m.priv
  tlb : m'.tlb = m.tlb

theorem translate_congr {m m' : Arch_Model.Machine} (h : SameX m m') (asid : BitVec 16) (base : BitVec 44)
    (vpn : BitVec 27) (ac : Arch_Model.AccessType) (p : LIFTRV.Priv) (mxr sum : Bool) :
    Arch_Model.translate m' asid base vpn ac p mxr sum =
      ((Arch_Model.translate m asid base vpn ac p mxr sum).1,
        { m' with tlb := (Arch_Model.translate m asid base vpn ac p mxr sum).2.tlb }) := by
  have hw := pt_walk_congr h.mhc vpn ac p mxr sum 2 base false
  obtain ⟨⟨h1, h2, h3⟩, h4, h5⟩ := h
  cases m'
  simp only at h1 h2 h3 h4 h5
  subst h1 h2 h3 h4 h5
  unfold Arch_Model.translate Arch_Model.translate_TLB_miss Arch_Model.lookup_TLB
  rw [hw]
  simp only
  split
  · rfl
  · split
    · rfl
    · split <;> rfl

theorem translateAddr_congr {m m' : Arch_Model.Machine} (h : SameX m m') (v : BitVec 64) (ac : Arch_Model.AccessType) :
    Arch_Model.translateAddr m' v ac =
      ((Arch_Model.translateAddr m v ac).1, { m' with tlb := (Arch_Model.translateAddr m v ac).2.tlb }) := by
  have hc := h.mhc.csr
  have hp := h.priv
  have ht := h.tlb
  unfold Arch_Model.translateAddr
  have htm : ∀ q, Arch_Model.translationMode m' q = Arch_Model.translationMode m q := by
    intro q; simp only [Arch_Model.translationMode, hc]
  simp only [htm, hc, hp, translate_congr h]
  split
  · cases m'; simp_all
  · split
    · cases m'; simp_all
    · rcases Arch_Model.translate m _ _ _ ac _ _ _ with ⟨r, m1⟩
      cases r <;> rfl


/-! ## The walk's result -/

theorem mask_bit9 (i : Nat) : ((1#44 <<< 9) - 1#44).getLsbD i = (decide (i < 44) && decide (i < 9)) := by
  rw [show (1#44 <<< 9) - 1#44 = BitVec.ofNat 44 (2 ^ 9 - 1) by decide, BitVec.getLsbD_ofNat,
    Nat.testBit_two_pow_sub_one]
theorem mask_bit18 (i : Nat) : ((1#44 <<< 18) - 1#44).getLsbD i = (decide (i < 44) && decide (i < 18)) := by
  rw [show (1#44 <<< 18) - 1#44 = BitVec.ofNat 44 (2 ^ 18 - 1) by decide, BitVec.getLsbD_ofNat,
    Nat.testBit_two_pow_sub_one]

theorem b511 : ∀ i, i < 9 → (511#44).getLsbD i = true := by decide
theorem b262143 : ∀ i, i < 18 → (262143#44).getLsbD i = true := by decide
theorem b511g (i : Nat) (h : i < 9) : (511#44)[i]'(by omega) = true := by
  have := b511 i h; rwa [BitVec.getLsbD_eq_getElem (by omega)] at this
theorem b262143g (i : Nat) (h : i < 18) : (262143#44)[i]'(by omega) = true := by
  have := b262143 i h; rwa [BitVec.getLsbD_eq_getElem (by omega)] at this

/-- What a walk that succeeds gives: a leaf at a level up to its start, whose permission check passed, whose page
number's low bits (below the leaf's level) are the virtual page number's. -/
theorem walk_ok_spec (m : Arch_Model.Machine) (vpn : BitVec 27) (ac : Arch_Model.AccessType) (p : LIFTRV.Priv)
    (mxr sum : Bool) : ∀ (level : Nat) (base : BitVec 44) (g : Bool) (o : Arch_Model.PTW_Output), level ≤ 2 →
      Arch_Model.pt_walk m vpn ac p mxr sum base level g = .Ok o →
      o.level ≤ level ∧ Arch_Model.check_PTE_permission ac p mxr sum (o.pte.extractLsb 7 0) = true ∧
        ∀ i, i < 9 * o.level → o.ppn.getLsbD i = vpn.getLsbD i := by
  intro level
  induction level with
  | zero =>
    intro base g o _ ho
    rw [Arch_Model.pt_walk] at ho
    dsimp only at ho
    repeat' split at ho
    all_goals first | (cases ho; done) | skip
    all_goals (simp only [Arch_Model.Result.Ok.injEq] at ho; subst ho)
    all_goals (refine ⟨Nat.le_refl _, ?_, fun i hi => by simp at hi⟩; simp_all)
  | succ l ih =>
    intro base g o hl ho
    rw [Arch_Model.pt_walk] at ho
    dsimp only at ho
    repeat' split at ho
    all_goals first | (cases ho; done) | skip
    · obtain ⟨h1, h2, h3⟩ := ih _ _ _ (by omega) ho
      exact ⟨by omega, h2, h3⟩
    all_goals (simp only [Arch_Model.Result.Ok.injEq] at ho; subst ho)
    all_goals refine ⟨Nat.le_refl _, by simp_all, ?_⟩
    all_goals intro i hi
    all_goals (rcases (show l = 0 ∨ l = 1 by omega) with rfl | rfl)
    all_goals first | (exfalso; omega) | skip
    all_goals simp only [Nat.reduceMul, Nat.reduceAdd, show (0 + 1 : Nat) > 0 by decide,
      show (1 + 1 : Nat) > 0 by decide, ite_true] at hi ⊢
    all_goals simp [BitVec.getLsbD_or, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_and, mask_bit9, mask_bit18,
      BitVec.getLsbD_setWidth, hi, show i < 44 by omega, show i < 27 by omega]
    all_goals first | (intro _; exact b511g i (by omega)) | (intro _; exact b262143g i (by omega))


/-! ## A TLB fill, then the same lookup -/

/-- The mask of a level. -/
abbrev lmask (l : Nat) : BitVec 45 := (1#45 <<< (l * 9)) - 1#45

theorem lmask_bits0 : ∀ i, i < 45 → (lmask 0).getLsbD i = decide (i < 0) := by decide
theorem lmask_bits1 : ∀ i, i < 45 → (lmask 1).getLsbD i = decide (i < 9) := by decide
theorem lmask_bits2 : ∀ i, i < 45 → (lmask 2).getLsbD i = decide (i < 18) := by decide

/-- The filled entry matches the page number it was filled for. -/
theorem match_fill (asid : BitVec 16) (vpn : BitVec 27) (ppn : BitVec 44) (pte pa : BitVec 64) (l : Nat) (hl : l ≤ 2)
    (g : Bool) :
    Arch_Model.match_TLB_Entry
      { asid := asid, global := g, pte := pte, pteAddr := pa, levelMask := lmask l,
        vpn := (vpn &&& ~~~((lmask l).truncate 27)).signExtend 45, ppn := ppn &&& ~~~((lmask l).truncate 44) }
      asid (vpn.signExtend 45) = true := by
  simp only [Arch_Model.match_TLB_Entry, beq_self_eq_true, Bool.or_true, Bool.true_and, beq_iff_eq]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  have hb : ∀ j, j < 45 → (lmask l).getLsbD j = decide (j < 9 * l) := by
    rcases (show l = 0 ∨ l = 1 ∨ l = 2 by omega) with rfl | rfl | rfl
    · exact lmask_bits0
    · exact lmask_bits1
    · exact lmask_bits2
  simp only [BitVec.getLsbD_signExtend, BitVec.getLsbD_and, BitVec.getLsbD_not, BitVec.getLsbD_setWidth,
    BitVec.truncate_eq_setWidth, hi, decide_true, Bool.true_and]
  by_cases h27 : i < 27
  · simp [h27, hb i hi, hb i (by omega)]
  · have h1 : ¬ (i < 9 * l) := by omega
    have h2 : (BitVec.setWidth 27 (lmask l)).msb = false := by
      rw [BitVec.msb_eq_getLsbD_last, BitVec.getLsbD_setWidth, hb 26 (by omega)]
      simp only [Nat.reduceSub, Nat.reduceLT, decide_true, Bool.true_and, decide_eq_false_iff_not]
      omega
    simp [h27, h1, h2, hb i hi]


/-- The filled entry's page number, with the virtual page number's low bits put back, is the walk's. -/
theorem ppn_fill (asid : BitVec 16) (vpn : BitVec 27) (ppn : BitVec 44) (pte pa : BitVec 64) (l : Nat) (hl : l ≤ 2)
    (g : Bool) (hlow : ∀ i, i < 9 * l → ppn.getLsbD i = vpn.getLsbD i) :
    Arch_Model.tlb_get_ppn
      { asid := asid, global := g, pte := pte, pteAddr := pa, levelMask := lmask l,
        vpn := (vpn &&& ~~~((lmask l).truncate 27)).signExtend 45, ppn := ppn &&& ~~~((lmask l).truncate 44) }
      vpn = ppn := by
  have hb : ∀ j, j < 45 → (lmask l).getLsbD j = decide (j < 9 * l) := by
    rcases (show l = 0 ∨ l = 1 ∨ l = 2 by omega) with rfl | rfl | rfl
    · exact lmask_bits0
    · exact lmask_bits1
    · exact lmask_bits2
  simp only [Arch_Model.tlb_get_ppn]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.truncate_eq_setWidth, BitVec.getLsbD_setWidth, BitVec.getLsbD_or, BitVec.getLsbD_and,
    BitVec.getLsbD_not, BitVec.getLsbD_signExtend, hi, decide_true, Bool.true_and, hb i (by omega),
    show i < 64 by omega, show i < 45 by omega]
  by_cases hl9 : i < 9 * l
  · have h27 : i < 27 := by omega
    simp [hl9, h27, hlow i hl9]
  · simp [hl9]

/-- Filling the same entry twice is filling it once. -/
theorem setIfInBounds_twice {α : Type} {n : Nat} (v : Vector α n) (i : Nat) (x : α) :
    (v.setIfInBounds i x).setIfInBounds i x = v.setIfInBounds i x := by
  apply Vector.ext
  intro j hj
  simp only [Vector.getElem_setIfInBounds]
  split <;> rfl


theorem getElem!_setIfInBounds' {α : Type} [Inhabited α] {n : Nat} (v : Vector α n) (i j : Nat) (x : α) (hi : i < n) :
    (v.setIfInBounds j x)[i]! = if j = i then x else v[i]! := by
  rw [getElem!_pos _ i hi, getElem!_pos v i hi, Vector.getElem_setIfInBounds]

/-- **A second lookup or walk after a TLB fill gives the same result and leaves the TLB as the first left it.** -/
theorem translate_idem (m : Arch_Model.Machine) (asid : BitVec 16) (base : BitVec 44) (vpn : BitVec 27)
    (ac : Arch_Model.AccessType) (p : LIFTRV.Priv) (mxr sum : Bool) :
    Arch_Model.translate (Arch_Model.translate m asid base vpn ac p mxr sum).2 asid base vpn ac p mxr sum =
      Arch_Model.translate m asid base vpn ac p mxr sum := by
  cases hl : Arch_Model.lookup_TLB m asid vpn with
  | some q =>
    have e : Arch_Model.translate m asid base vpn ac p mxr sum =
        (Arch_Model.translate_TLB_hit q.2 vpn ac p mxr sum, m) := by
      simp only [Arch_Model.translate, hl]
    rw [e]; exact e
  | none =>
    cases hw : Arch_Model.pt_walk m vpn ac p mxr sum base 2 false with
    | Err f =>
      have e : Arch_Model.translate m asid base vpn ac p mxr sum = (.Err f, m) := by
        simp only [Arch_Model.translate, hl, Arch_Model.translate_TLB_miss, hw]
      rw [e]; exact e
    | Ok o =>
      cases hu : Arch_Model.update_PTE_Bits o.pte ac with
      | some x =>
        have e : Arch_Model.translate m asid base vpn ac p mxr sum = (.Err .PTW_PTE_Update, m) := by
          simp only [Arch_Model.translate, hl, Arch_Model.translate_TLB_miss, hw, hu]
        rw [e]; exact e
      | none =>
        have e : Arch_Model.translate m asid base vpn ac p mxr sum =
            (.Ok o.ppn, Arch_Model.add_to_TLB m asid vpn o.ppn o.pte o.pteAddr o.level o.global) := by
          simp only [Arch_Model.translate, hl, Arch_Model.translate_TLB_miss, hw, hu]
        rw [e]
        obtain ⟨hlev, hchk, hlow⟩ := walk_ok_spec m vpn ac p mxr sum 2 base false o (Nat.le_refl _) hw
        have hsame : SameMHC m (Arch_Model.add_to_TLB m asid vpn o.ppn o.pte o.pteAddr o.level o.global) :=
          ⟨rfl, rfl, rfl⟩
        have hw1 := pt_walk_congr hsame vpn ac p mxr sum 2 base false
        unfold Arch_Model.lookup_TLB at hl
        simp only [Arch_Model.translate, Arch_Model.lookup_TLB, Arch_Model.translate_TLB_miss, hw1, hw, hu]
        simp only [Arch_Model.add_to_TLB]
        rw [getElem!_setIfInBounds' _ _ _ _ (tlb_hash_lt vpn)]
        rw [show (1#45 <<< (o.level * 9)) - 1#45 = lmask o.level from rfl]
        by_cases hidx : Arch_Model.tlb_hash (vpn &&& ~~~BitVec.truncate 27 (lmask o.level)) = Arch_Model.tlb_hash vpn
        · rw [ite_eq_left hidx]
          simp only [match_fill asid vpn o.ppn o.pte o.pteAddr o.level hlev o.global, ite_true,
            Arch_Model.translate_TLB_hit, hchk, Bool.not_true, Bool.false_eq_true, ite_false, hu,
            ppn_fill asid vpn o.ppn o.pte o.pteAddr o.level hlev o.global hlow]
        · rw [ite_eq_right hidx]
          simp only at hl
          simp only [hl, setIfInBounds_twice]


/-- **A second translation after the TLB fill gives the same result and leaves the machine as the first left it.** -/
theorem translateAddr_idem (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    Arch_Model.translateAddr (Arch_Model.translateAddr m v ac).2 v ac = Arch_Model.translateAddr m v ac := by
  by_cases hb : Arch_Model.translationMode m (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv) = .Bare
  · have e : Arch_Model.translateAddr m v ac = (.Ok v, m) := by simp only [Arch_Model.translateAddr, hb]
    rw [e]; exact e
  · by_cases hv : (v != BitVec.signExtend 64 (BitVec.extractLsb 38 0 v)) = true
    · have e : Arch_Model.translateAddr m v ac =
          (.Err (Arch_Model.translationException ac .PTW_Invalid_Addr), m) := by
        unfold Arch_Model.translateAddr; dsimp only; split
        · exact absurd (by assumption) hb
        · simp only [hv, ite_true]
      rw [e]; exact e
    · rcases hT : Arch_Model.translate m (Arch_Model._get_Satp64_Asid m.csr.satp) (Arch_Model._get_Satp64_PPN m.csr.satp)
          (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) ac (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv)
          (Arch_Model._get_Mstatus_MXR m.csr.mstatus == 1#1) (Arch_Model._get_Mstatus_SUM m.csr.mstatus == 1#1)
        with ⟨r, m1⟩
      obtain ⟨t, rfl⟩ := translate_frame _ _ _ _ _ _ _ _ _ _ hT
      have hT2 := translate_idem m (Arch_Model._get_Satp64_Asid m.csr.satp) (Arch_Model._get_Satp64_PPN m.csr.satp)
          (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) ac (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv)
          (Arch_Model._get_Mstatus_MXR m.csr.mstatus == 1#1) (Arch_Model._get_Mstatus_SUM m.csr.mstatus == 1#1)
      rw [hT] at hT2
      have hb' : Arch_Model.translationMode { m with tlb := t }
          (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv) ≠ .Bare := hb
      have e : ∀ m' : Arch_Model.Machine, m'.csr = m.csr → m'.priv = m.priv →
          Arch_Model.translationMode m' (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv) ≠ .Bare →
          Arch_Model.translateAddr m' v ac =
            match Arch_Model.translate m' (Arch_Model._get_Satp64_Asid m.csr.satp)
                (Arch_Model._get_Satp64_PPN m.csr.satp) (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) ac
                (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv)
                (Arch_Model._get_Mstatus_MXR m.csr.mstatus == 1#1) (Arch_Model._get_Mstatus_SUM m.csr.mstatus == 1#1) with
            | (.Ok ppn, m'') => (.Ok ((ppn ++ v.extractLsb 11 0).zeroExtend 64), m'')
            | (.Err f, m'') => (.Err (Arch_Model.translationException ac f), m'') := by
        intro m' hc hp hnb
        unfold Arch_Model.translateAddr
        dsimp only
        rw [hc, hp]
        split
        · exact absurd (by assumption) hnb
        · simp only [hv, Bool.false_eq_true, ite_false]
          rfl
      rw [e m rfl rfl hb, hT]
      cases r <;> (simp only; rw [e { m with tlb := t } rfl rfl hb', hT2])


/-! ## `XlatOK` for every translation mode, under `Rel` -/

theorem tlbOfSail_toSail (X : Arch_Model.TLB) : tlbOfSail (tlbToSail X) = X := by
  apply Vector.ext
  intro i hi
  simp only [tlbToSail, tlbOfSail, Vector.getElem_map, Option.map_map]
  cases X[i] with
  | none => rfl
  | some e => rfl

/-- **The translations the bridge covers**: Bare, or Sv39 with every PTE the walk may read in RAM outside the
windows. A predicate on `Arch_Model`'s machine alone. -/
def XlatW (a : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) : Prop :=
  Arch_Model.translationMode a (Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv) = .Sv39 →
    WalkOK a (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) (Arch_Model._get_Satp64_PPN a.csr.satp) 2

theorem MemOK.congr_mhc {m m' : Arch_Model.Machine} (h : SameMHC m m') {x : BitVec 64} {n : Nat} (hm : MemOK m x n) :
    MemOK m' x n := by
  obtain ⟨h1, h2, h3⟩ := h
  refine ⟨hm.pos, hm.ram, ?_, ?_⟩
  · have := hm.mmio_r
    unfold Arch_Model.within_mmio_readable Arch_Model.within_htif_readable Arch_Model.within_htif_writable at this ⊢
    rw [h2]; exact this
  · have := hm.mmio_w
    unfold Arch_Model.within_mmio_writable Arch_Model.within_htif_writable at this ⊢
    rw [h2]; exact this

theorem WalkOK.congr {m m' : Arch_Model.Machine} (h : SameMHC m m') (vpn : BitVec 27) :
    ∀ (l : Nat) (base : BitVec 44), WalkOK m vpn base l → WalkOK m' vpn base l := by
  intro l
  induction l with
  | zero => intro base hw; exact MemOK.congr_mhc h hw
  | succ l ih =>
    intro base hw
    refine ⟨MemOK.congr_mhc h hw.1, ?_⟩
    have := hw.2
    rw [h.mem]
    exact ih _ this

/-- `Arch_Model`'s translation keeps the page offset. -/
theorem xlat_offset (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) (pa : BitVec 64)
    (h : (Arch_Model.translateAddr m v ac).1 = .Ok pa) : pa.toNat % 4096 = v.toNat % 4096 := by
  unfold Arch_Model.translateAddr at h
  dsimp only at h
  split at h
  · simp only [Arch_Model.Result.Ok.injEq] at h; subst h; rfl
  · split at h
    · simp at h
    · split at h
      · simp only [Arch_Model.Result.Ok.injEq] at h
        subst h
        simp [BitVec.toNat_setWidth, BitVec.toNat_append, BitVec.extractLsb]
        rw [← Nat.shiftLeft_add_eq_or_of_lt (Nat.mod_lt _ (by decide : 2 ^ 12 > 0)), Nat.shiftLeft_eq]
        omega
      · simp at h


variable {a : Arch_Model.Machine} {s : St}

/-- The class on the machine after the translation's fill. -/
theorem XlatW.fill {v : BitVec 64} {ac : Arch_Model.AccessType} (hw : XlatW a v ac) (v' : BitVec 64)
    (ac' : Arch_Model.AccessType) : XlatW (Arch_Model.translateAddr a v' ac').2 v ac := by
  obtain ⟨t, ht⟩ := translateAddr_frame a v' ac'
  rw [ht]
  intro hm
  exact WalkOK.congr (m := a) (m' := { a with tlb := t }) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm)

/-- Sail's state after the translation's fill holds `Arch_Model`'s machine after it. -/
theorem Rel.fill (h : Rel a s) (ac : Arch_Model.AccessType) (v : BitVec 64) (hw : XlatW a v ac) :
    sailFill s v (accToSail ac) = s.setReg .tlb (tlbToSail (Arch_Model.translateAddr a v ac).2.tlb) ∧
      Rel (Arch_Model.translateAddr a v ac).2 (sailFill s v (accToSail ac)) := by
  have E := h.translateAddr_eq ac v hw
  have hfill : sailFill s v (accToSail ac) = s.setReg .tlb (tlbToSail (Arch_Model.translateAddr a v ac).2.tlb) := by
    simp only [sailFill, stateOf, E]
  refine ⟨hfill, ?_⟩
  obtain ⟨t, ht⟩ := translateAddr_frame a v ac
  rw [hfill, ht]
  have := h.setTlb (tlbToSail t)
  rwa [tlbOfSail_toSail] at this

/-- **`XlatOK` in every translation mode the bridge covers**: Bare, or Sv39 with the walk in RAM. -/
theorem Rel.xlatOK (h : Rel a s) (ac : Arch_Model.AccessType) (v : BitVec 64) (hw : XlatW a v ac) :
    XlatOK s v (accToSail ac) := by
  have E := h.translateAddr_eq ac v hw
  obtain ⟨hfill, hrel⟩ := h.fill ac v hw
  refine ⟨⟨_, _, E⟩, ?_, ?_, ?_⟩
  · intro r hr
    rw [E, hfill] at hr
    have hr' := (EStateM.Result.ok.inj hr).1
    have E2 := hrel.translateAddr_eq ac v (hw.fill v ac)
    rw [E2, translateAddr_idem, hfill, St.setReg_setReg, ← hr']
  · intro e he
    simp only [sailXlat, E] at he
    cases hx : (Arch_Model.translateAddr a v ac).1 with
    | Ok pa => rw [hx] at he; simp [xaToSail] at he
    | Err e' =>
      rw [hx] at he
      simp only [xaToSail, Sail.Result.Err.injEq] at he
      rw [← he, excOfSail_excToSail]
  · intro pa hpa
    simp only [sailXlat, E] at hpa
    cases hx : (Arch_Model.translateAddr a v ac).1 with
    | Ok pa' =>
      rw [hx] at hpa
      simp only [xaToSail, Sail.Result.Ok.injEq] at hpa
      subst hpa
      exact xlat_offset a v ac pa' hx
    | Err e' => rw [hx] at hpa; simp [xaToSail] at hpa


/-! ## Another access type after the fill: an AMO's read and write after its `ReadWrite` translation -/

/-- An access type `ac'` whose PTE permission check the check of `ac` implies, whose A/D test passes where `ac`'s does,
and whose effective privilege is `ac`'s. -/
structure AccSub (ac ac' : Arch_Model.AccessType) : Prop where
  chk : ∀ p mxr sum f, Arch_Model.check_PTE_permission ac p mxr sum f = true →
    Arch_Model.check_PTE_permission ac' p mxr sum f = true
  upd : ∀ pte, Arch_Model.update_PTE_Bits pte ac = none → Arch_Model.update_PTE_Bits pte ac' = none
  eff : ∀ ms p, Arch_Model.effectivePrivilege ac' ms p = Arch_Model.effectivePrivilege ac ms p

theorem accSub_rw_read : AccSub .ReadWrite .Read := by
  refine ⟨?_, ?_, fun _ _ => rfl⟩
  · intro p mxr sum f h
    cases p <;> simp_all [Arch_Model.check_PTE_permission, Arch_Model.is_load_store]
  · intro pte h
    simp only [Arch_Model.update_PTE_Bits] at h ⊢
    split at h
    · cases h
    · next hc =>
      rw [ite_eq_right]
      simp_all

theorem accSub_rw_write : AccSub .ReadWrite .Write := by
  refine ⟨?_, ?_, fun _ _ => rfl⟩
  · intro p mxr sum f h
    cases p <;> simp_all [Arch_Model.check_PTE_permission, Arch_Model.is_load_store]
  · intro pte h
    simp only [Arch_Model.update_PTE_Bits] at h ⊢
    split at h
    · cases h
    · next hc =>
      rw [ite_eq_right]
      simp_all

theorem pt_walk_sub {ac ac' : Arch_Model.AccessType} (hs : AccSub ac ac') (m : Arch_Model.Machine) (vpn : BitVec 27)
    (p : LIFTRV.Priv) (mxr sum : Bool) : ∀ (level : Nat) (base : BitVec 44) (g : Bool) (o : Arch_Model.PTW_Output),
    Arch_Model.pt_walk m vpn ac p mxr sum base level g = .Ok o →
    Arch_Model.pt_walk m vpn ac' p mxr sum base level g = .Ok o := by
  intro level
  induction level with
  | zero =>
    intro base g o ho
    rw [Arch_Model.pt_walk] at ho ⊢
    dsimp only at ho ⊢
    split at ho
    · cases ho
    · next pte hpte =>
      split at ho
      · cases ho
      · next hinv =>
        simp only [hinv, Bool.false_eq_true, ite_false]
        split at ho
        · cases ho
        · next hnl =>
          simp only [hnl, Bool.false_eq_true, ite_false]
          split at ho
          · cases ho
          · next hmis =>
            simp only [hmis, ite_false]
            split at ho
            · cases ho
            · next hchk =>
              have hc : Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 (pte.cast (by decide) : BitVec 64)) = true := by
                simpa using hchk
              simp only [hs.chk _ _ _ _ hc, Bool.not_true, Bool.false_eq_true, ite_false]
              exact ho
  | succ l ih =>
    intro base g o ho
    rw [Arch_Model.pt_walk] at ho ⊢
    dsimp only at ho ⊢
    split at ho
    · cases ho
    · next pte hpte =>
      split at ho
      · cases ho
      · next hinv =>
        simp only [hinv, Bool.false_eq_true, ite_false]
        split at ho
        · next hnl =>
          simp only [hnl, ite_true]
          exact ih _ _ _ ho
        · next hnl =>
          simp only [hnl, Bool.false_eq_true, ite_false]
          split at ho
          · cases ho
          · next hmis =>
            simp only [hmis, ite_false]
            split at ho
            · cases ho
            · next hchk =>
              have hc : Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 (pte.cast (by decide) : BitVec 64)) = true := by
                simpa using hchk
              simp only [hs.chk _ _ _ _ hc, Bool.not_true, Bool.false_eq_true, ite_false]
              exact ho


theorem hit_sub {ac ac' : Arch_Model.AccessType} (hs : AccSub ac ac') (ent : Arch_Model.TLB_Entry) (vpn : BitVec 27)
    (p : LIFTRV.Priv) (mxr sum : Bool) (ppn : BitVec 44)
    (h : Arch_Model.translate_TLB_hit ent vpn ac p mxr sum = .Ok ppn) :
    Arch_Model.translate_TLB_hit ent vpn ac' p mxr sum = .Ok ppn := by
  unfold Arch_Model.translate_TLB_hit at h ⊢
  dsimp only at h ⊢
  split at h
  · cases h
  · next hc =>
    have hc' : Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 ent.pte) = true := by simpa using hc
    simp only [hs.chk _ _ _ _ hc', Bool.not_true, Bool.false_eq_true, ite_false]
    split at h
    · next hu => rw [hs.upd _ hu]; exact h
    · cases h

/-- **A translation for `ac'` after a successful translation for `ac` and its fill** (`AccSub ac ac'`: `ac'`'s check
follows from `ac`'s) gives the same page number and fills nothing more: a TLB hit stays a hit whose checks pass; a miss
filled the walk's leaf, which the second lookup finds, or (a superpage whose slot differs) the walk for `ac'` finds the
same leaf and fills the same entry again. -/
theorem translate_sub {ac ac' : Arch_Model.AccessType} (hs : AccSub ac ac') (m : Arch_Model.Machine) (asid : BitVec 16)
    (base : BitVec 44) (vpn : BitVec 27) (p : LIFTRV.Priv) (mxr sum : Bool) (ppn : BitVec 44) (m1 : Arch_Model.Machine)
    (h : Arch_Model.translate m asid base vpn ac p mxr sum = (.Ok ppn, m1)) :
    Arch_Model.translate m1 asid base vpn ac' p mxr sum = (.Ok ppn, m1) := by
  cases hl : Arch_Model.lookup_TLB m asid vpn with
  | some q =>
    have e : Arch_Model.translate m asid base vpn ac p mxr sum =
        (Arch_Model.translate_TLB_hit q.2 vpn ac p mxr sum, m) := by
      simp only [Arch_Model.translate, hl]
    rw [e] at h
    simp only [Prod.mk.injEq] at h
    obtain ⟨hh, rfl⟩ := h
    simp only [Arch_Model.translate, hl, hit_sub hs _ _ _ _ _ _ hh]
  | none =>
    cases hw : Arch_Model.pt_walk m vpn ac p mxr sum base 2 false with
    | Err f =>
      have e : Arch_Model.translate m asid base vpn ac p mxr sum = (.Err f, m) := by
        simp only [Arch_Model.translate, hl, Arch_Model.translate_TLB_miss, hw]
      rw [e] at h; simp at h
    | Ok o =>
      cases hu : Arch_Model.update_PTE_Bits o.pte ac with
      | some x =>
        have e : Arch_Model.translate m asid base vpn ac p mxr sum = (.Err .PTW_PTE_Update, m) := by
          simp only [Arch_Model.translate, hl, Arch_Model.translate_TLB_miss, hw, hu]
        rw [e] at h; simp at h
      | none =>
        have e : Arch_Model.translate m asid base vpn ac p mxr sum =
            (.Ok o.ppn, Arch_Model.add_to_TLB m asid vpn o.ppn o.pte o.pteAddr o.level o.global) := by
          simp only [Arch_Model.translate, hl, Arch_Model.translate_TLB_miss, hw, hu]
        rw [e] at h
        simp only [Prod.mk.injEq, Arch_Model.Result.Ok.injEq] at h
        obtain ⟨rfl, rfl⟩ := h
        obtain ⟨hlev, hchk, hlow⟩ := walk_ok_spec m vpn ac p mxr sum 2 base false o (Nat.le_refl _) hw
        have hchk' := hs.chk _ _ _ _ hchk
        have hu' := hs.upd _ hu
        have hw' := pt_walk_sub hs m vpn p mxr sum 2 base false o hw
        have hsame : SameMHC m (Arch_Model.add_to_TLB m asid vpn o.ppn o.pte o.pteAddr o.level o.global) :=
          ⟨rfl, rfl, rfl⟩
        have hw1 := pt_walk_congr hsame vpn ac' p mxr sum 2 base false
        unfold Arch_Model.lookup_TLB at hl
        simp only [Arch_Model.translate, Arch_Model.lookup_TLB, Arch_Model.translate_TLB_miss, hw1, hw', hu']
        simp only [Arch_Model.add_to_TLB]
        rw [getElem!_setIfInBounds' _ _ _ _ (tlb_hash_lt vpn)]
        rw [show (1#45 <<< (o.level * 9)) - 1#45 = lmask o.level from rfl]
        by_cases hidx : Arch_Model.tlb_hash (vpn &&& ~~~BitVec.truncate 27 (lmask o.level)) = Arch_Model.tlb_hash vpn
        · rw [ite_eq_left hidx]
          simp only [match_fill asid vpn o.ppn o.pte o.pteAddr o.level hlev o.global, ite_true,
            Arch_Model.translate_TLB_hit, hchk', Bool.not_true, Bool.false_eq_true, ite_false, hu',
            ppn_fill asid vpn o.ppn o.pte o.pteAddr o.level hlev o.global hlow]
        · rw [ite_eq_right hidx]
          simp only at hl
          simp only [hl, setIfInBounds_twice]

/-- **A translation for `ac'` on the machine after a successful translation for `ac`** (`AccSub ac ac'`) gives the
same physical address and leaves that machine. -/
theorem translateAddr_sub {ac ac' : Arch_Model.AccessType} (hs : AccSub ac ac') (m : Arch_Model.Machine)
    (v pa : BitVec 64) (m1 : Arch_Model.Machine) (h : Arch_Model.translateAddr m v ac = (.Ok pa, m1)) :
    Arch_Model.translateAddr m1 v ac' = (.Ok pa, m1) := by
  have he := hs.eff m.csr.mstatus m.priv
  by_cases hb : Arch_Model.translationMode m (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv) = .Bare
  · have e : Arch_Model.translateAddr m v ac = (.Ok v, m) := by simp only [Arch_Model.translateAddr, hb]
    rw [e] at h
    simp only [Prod.mk.injEq, Arch_Model.Result.Ok.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    simp only [Arch_Model.translateAddr, he, hb]
  · by_cases hv : (v != BitVec.signExtend 64 (BitVec.extractLsb 38 0 v)) = true
    · have e : Arch_Model.translateAddr m v ac =
          (.Err (Arch_Model.translationException ac .PTW_Invalid_Addr), m) := by
        unfold Arch_Model.translateAddr; dsimp only; split
        · exact absurd (by assumption) hb
        · simp only [hv, ite_true]
      rw [e] at h; simp at h
    · rcases hT : Arch_Model.translate m (Arch_Model._get_Satp64_Asid m.csr.satp) (Arch_Model._get_Satp64_PPN m.csr.satp)
          (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) ac (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv)
          (Arch_Model._get_Mstatus_MXR m.csr.mstatus == 1#1) (Arch_Model._get_Mstatus_SUM m.csr.mstatus == 1#1)
        with ⟨r, m2⟩
      have e : ∀ (m' : Arch_Model.Machine) (ac'' : Arch_Model.AccessType), m'.csr = m.csr → m'.priv = m.priv →
          Arch_Model.effectivePrivilege ac'' m.csr.mstatus m.priv = Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv →
          Arch_Model.translateAddr m' v ac'' =
            match Arch_Model.translate m' (Arch_Model._get_Satp64_Asid m.csr.satp)
                (Arch_Model._get_Satp64_PPN m.csr.satp) (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) ac''
                (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv)
                (Arch_Model._get_Mstatus_MXR m.csr.mstatus == 1#1) (Arch_Model._get_Mstatus_SUM m.csr.mstatus == 1#1) with
            | (.Ok ppn, m'') => (.Ok ((ppn ++ v.extractLsb 11 0).zeroExtend 64), m'')
            | (.Err f, m'') => (.Err (Arch_Model.translationException ac'' f), m'') := by
        intro m' ac'' hc hp hep
        unfold Arch_Model.translateAddr
        dsimp only
        rw [hc, hp, hep]
        have hnb : Arch_Model.translationMode m' (Arch_Model.effectivePrivilege ac m.csr.mstatus m.priv) ≠ .Bare := by
          simp only [Arch_Model.translationMode, hc] at hb ⊢; exact hb
        split
        · exact absurd (by assumption) hnb
        · simp only [hv, Bool.false_eq_true, ite_false]
          rfl
      rw [e m ac rfl rfl rfl, hT] at h
      cases r with
      | Err f => simp at h
      | Ok ppn =>
        simp only [Prod.mk.injEq, Arch_Model.Result.Ok.injEq] at h
        obtain ⟨rfl, rfl⟩ := h
        obtain ⟨t, rfl⟩ := translate_frame _ _ _ _ _ _ _ _ _ _ hT
        rw [e { m with tlb := t } ac' rfl rfl he, translate_sub hs _ _ _ _ _ _ _ ppn _ hT]

/-- **After an AMO's `ReadWrite` translation and its fill, a translation for a read and one for a write give the same
physical address and leave the filled machine.** -/
theorem translateAddr_rw_fill (m : Arch_Model.Machine) (v pa : BitVec 64)
    (h : Arch_Model.xlatPA m v .ReadWrite = .Ok pa) :
    Arch_Model.translateAddr (Arch_Model.xlatFill m v .ReadWrite) v .Read = (.Ok pa, Arch_Model.xlatFill m v .ReadWrite) ∧
      Arch_Model.translateAddr (Arch_Model.xlatFill m v .ReadWrite) v .Write =
        (.Ok pa, Arch_Model.xlatFill m v .ReadWrite) := by
  have e : Arch_Model.translateAddr m v .ReadWrite = (.Ok pa, Arch_Model.xlatFill m v .ReadWrite) := by
    simp only [Arch_Model.xlatPA] at h
    simp only [Arch_Model.xlatFill, ← h]
  exact ⟨translateAddr_sub accSub_rw_read m v pa _ e, translateAddr_sub accSub_rw_write m v pa _ e⟩


theorem XlatW_rw (a : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) (hac : ac ≠ .InstructionFetch) :
    XlatW a v ac = XlatW a v .ReadWrite := by
  cases ac <;> first | rfl | exact absurd rfl hac

/-- **An AMO's translation under `Rel`** (`AmoXlat`): where the bridge covers the `ReadWrite` translation (`XlatW`) and
`Arch_Model`'s succeeds, Sail's succeeds with the same physical address (`amoPA`), on its fill a translation for a read
and one for a write find that address and leave the fill (`translateAddr_rw_fill`, then `Rel.translateAddr_eq` on the
fill), and the fill holds `Arch_Model`'s filled machine. -/
theorem Rel.amoXlat (h : Rel a s) {v pa : BitVec 64} (hw : XlatW a v .ReadWrite)
    (hpa : Arch_Model.xlatPA a v .ReadWrite = .Ok pa) :
    AmoXlat s v ∧ amoPA s v = pa ∧
      Rel (Arch_Model.xlatFill a v .ReadWrite) (sailFill s v (AccessType.ReadWrite (Data, Data))) := by
  have hT : Arch_Model.translateAddr a v .ReadWrite = (.Ok pa, Arch_Model.xlatFill a v .ReadWrite) := by
    simp only [Arch_Model.xlatPA] at hpa; simp only [Arch_Model.xlatFill, ← hpa]
  have E := h.translateAddr_eq .ReadWrite v hw
  obtain ⟨hfill, hrel⟩ := h.fill .ReadWrite v hw
  have hx := (h.xlatOK .ReadWrite v hw).1
  rw [hT] at E hfill hrel
  simp only [accToSail, xaToSail] at E hfill hrel hx
  obtain ⟨hR, hW⟩ := translateAddr_rw_fill a v pa hpa
  have hwR : XlatW (Arch_Model.xlatFill a v .ReadWrite) v .Read :=
    XlatW.fill (by rw [XlatW_rw a v .Read (by decide)]; exact hw) v .ReadWrite
  have hwW : XlatW (Arch_Model.xlatFill a v .ReadWrite) v .Write :=
    XlatW.fill (by rw [XlatW_rw a v .Write (by decide)]; exact hw) v .ReadWrite
  have ER := hrel.translateAddr_eq .Read v hwR
  have EW := hrel.translateAddr_eq .Write v hwW
  rw [hR] at ER
  rw [hW] at EW
  simp only [accToSail, xaToSail] at ER EW
  rw [hfill, St.setReg_setReg] at ER EW
  have hp : amoPA s v = pa := by simp only [amoPA, sailXlat, E]
  refine ⟨⟨hx, pa, ?_, ?_, ?_⟩, hp, hrel⟩
  · rw [hfill]; exact E
  · rw [hfill]; exact ER
  · rw [hfill]; exact EW

end LIFTRV64Sail.Sail_Bridge
