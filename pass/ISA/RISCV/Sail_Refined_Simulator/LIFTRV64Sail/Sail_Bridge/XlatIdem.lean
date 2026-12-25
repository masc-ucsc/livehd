/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: a translation twice, and `XlatOK` in Sv39

What the reading's `XlatOK` asks of a data access's translation, proved for every translation mode the bridge covers
(`XlatW`: Bare, or Sv39 with every PTE the walk may read in RAM outside the windows), from `Rel.translateAddr_eq`
(`Xlat.lean`) and facts of `RV64_Arch_Model`'s side alone, which are Sail-free (`Arch_Facts/Xlat.lean`): translation reads
only the machine's memory, HTIF, CSRs, privilege and TLB and changes only the TLB; a second translation after the TLB
fill gives the same result and the same machine (`translateAddr_idem`); the page offset is kept (`xlat_offset`); after a
successful `ReadWrite` translation and its fill, a translation for a read and one for a write give the same physical
address and fill nothing more (`translateAddr_rw_fill`). Here:
- the class on a machine with the same memory, HTIF and CSRs (`MemOK.congr_mhc`, `WalkOK.congr`, `XlatW.fill`);
- `Rel.fill` (Sail's state after the fill holds `RV64_Arch_Model`'s machine after it) and `Rel.xlatOK`;
- **an AMO's translation under `Rel`**: Sail's AMO translation is `AmoXlat` (`Rel.amoXlat`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Xlat
import LIFTRV64Sail.Arch_Facts.Xlat

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000
set_option maxRecDepth 8000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-! ## `XlatOK` for every translation mode, under `Rel` -/

theorem tlbOfSail_toSail (X : RV64_Arch_Model.TLB) : tlbOfSail (tlbToSail X) = X := by
  apply Vector.ext
  intro i hi
  simp only [tlbToSail, tlbOfSail, Vector.getElem_map, Option.map_map]
  cases X[i] with
  | none => rfl
  | some e => rfl

/-- **The translations the bridge covers**: Bare, or Sv39 with every PTE the walk may read in RAM outside the
windows. A predicate on `RV64_Arch_Model`'s machine alone. -/
def XlatW (a : RV64_Arch_Model.Machine) (v : BitVec 64) (ac : RV64_Arch_Model.AccessType) : Prop :=
  RV64_Arch_Model.translationMode a (RV64_Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv) = .Sv39 →
    WalkOK a (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) (RV64_Arch_Model._get_Satp64_PPN a.csr.satp) 2

theorem MemOK.congr_mhc {m m' : RV64_Arch_Model.Machine} (h : SameMHC m m') {x : BitVec 64} {n : Nat} (hm : MemOK m x n) :
    MemOK m' x n := by
  obtain ⟨h1, h2, h3⟩ := h
  refine ⟨hm.pos, hm.ram, ?_, ?_⟩
  · have := hm.mmio_r
    unfold RV64_Arch_Model.within_mmio_readable RV64_Arch_Model.within_htif_readable RV64_Arch_Model.within_htif_writable at this ⊢
    rw [h2]; exact this
  · have := hm.mmio_w
    unfold RV64_Arch_Model.within_mmio_writable RV64_Arch_Model.within_htif_writable at this ⊢
    rw [h2]; exact this

theorem WalkOK.congr {m m' : RV64_Arch_Model.Machine} (h : SameMHC m m') (vpn : BitVec 27) :
    ∀ (l : Nat) (base : BitVec 44), WalkOK m vpn base l → WalkOK m' vpn base l := by
  intro l
  induction l with
  | zero => intro base hw; exact MemOK.congr_mhc h hw
  | succ l ih =>
    intro base hw
    refine ⟨MemOK.congr_mhc h hw.1, ?_⟩
    have := hw.2
    dsimp only at this ⊢
    rw [h.mem, pte_is_invalid_congr h]
    intro hi hl
    exact ih _ (this hi hl)

variable {a : RV64_Arch_Model.Machine} {s : St}

/-- The class on the machine after the translation's fill. -/
theorem XlatW.fill {v : BitVec 64} {ac : RV64_Arch_Model.AccessType} (hw : XlatW a v ac) (v' : BitVec 64)
    (ac' : RV64_Arch_Model.AccessType) : XlatW (RV64_Arch_Model.translateAddr a v' ac').2 v ac := by
  obtain ⟨t, ht⟩ := translateAddr_frame a v' ac'
  rw [ht]
  intro hm
  exact WalkOK.congr (m := a) (m' := { a with tlb := t }) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm)

/-- Sail's state after the translation's fill holds `RV64_Arch_Model`'s machine after it. -/
theorem Rel.fill (h : Rel a s) (ac : RV64_Arch_Model.AccessType) (v : BitVec 64) (hw : XlatW a v ac) :
    sailFill s v (accToSail ac) = s.setReg .tlb (tlbToSail (RV64_Arch_Model.translateAddr a v ac).2.tlb) ∧
      Rel (RV64_Arch_Model.translateAddr a v ac).2 (sailFill s v (accToSail ac)) := by
  have E := h.translateAddr_eq ac v hw
  have hfill : sailFill s v (accToSail ac) = s.setReg .tlb (tlbToSail (RV64_Arch_Model.translateAddr a v ac).2.tlb) := by
    simp only [sailFill, stateOf, E]
  refine ⟨hfill, ?_⟩
  obtain ⟨t, ht⟩ := translateAddr_frame a v ac
  rw [hfill, ht]
  have := h.setTlb (tlbToSail t)
  rwa [tlbOfSail_toSail] at this

/-- **`XlatOK` in every translation mode the bridge covers**: Bare, or Sv39 with the walk in RAM. -/
theorem Rel.xlatOK (h : Rel a s) (ac : RV64_Arch_Model.AccessType) (v : BitVec 64) (hw : XlatW a v ac) :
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
    cases hx : (RV64_Arch_Model.translateAddr a v ac).1 with
    | Ok pa => rw [hx] at he; simp [xaToSail] at he
    | Err e' =>
      rw [hx] at he
      simp only [xaToSail, Sail.Result.Err.injEq] at he
      rw [← he, excOfSail_excToSail]
  · intro pa hpa
    simp only [sailXlat, E] at hpa
    cases hx : (RV64_Arch_Model.translateAddr a v ac).1 with
    | Ok pa' =>
      rw [hx] at hpa
      simp only [xaToSail, Sail.Result.Ok.injEq] at hpa
      subst hpa
      exact xlat_offset a v ac pa' hx
    | Err e' => rw [hx] at hpa; simp [xaToSail] at hpa

/-! ## An AMO's translation under `Rel` -/

theorem XlatW_rw (a : RV64_Arch_Model.Machine) (v : BitVec 64) (ac : RV64_Arch_Model.AccessType) (hac : ac ≠ .InstructionFetch) :
    XlatW a v ac = XlatW a v .ReadWrite := by
  cases ac <;> first | rfl | exact absurd rfl hac

/-- **An AMO's translation under `Rel`** (`AmoXlat`): where the bridge covers the `ReadWrite` translation (`XlatW`) and
`RV64_Arch_Model`'s succeeds, Sail's succeeds with the same physical address (`amoPA`), on its fill a translation for a read
and one for a write find that address and leave the fill (`translateAddr_rw_fill`, then `Rel.translateAddr_eq` on the
fill), and the fill holds `RV64_Arch_Model`'s filled machine. -/
theorem Rel.amoXlat (h : Rel a s) {v pa : BitVec 64} (hw : XlatW a v .ReadWrite)
    (hpa : RV64_Arch_Model.xlatPA a v .ReadWrite = .Ok pa) :
    AmoXlat s v ∧ amoPA s v = pa ∧
      Rel (RV64_Arch_Model.xlatFill a v .ReadWrite) (sailFill s v (AccessType.ReadWrite (Data, Data))) := by
  have hT : RV64_Arch_Model.translateAddr a v .ReadWrite = (.Ok pa, RV64_Arch_Model.xlatFill a v .ReadWrite) := by
    simp only [RV64_Arch_Model.xlatPA] at hpa; simp only [RV64_Arch_Model.xlatFill, ← hpa]
  have E := h.translateAddr_eq .ReadWrite v hw
  obtain ⟨hfill, hrel⟩ := h.fill .ReadWrite v hw
  have hx := (h.xlatOK .ReadWrite v hw).1
  rw [hT] at E hfill hrel
  simp only [accToSail, xaToSail] at E hfill hrel hx
  obtain ⟨hR, hW⟩ := translateAddr_rw_fill a v pa hpa
  have hwR : XlatW (RV64_Arch_Model.xlatFill a v .ReadWrite) v .Read :=
    XlatW.fill (by rw [XlatW_rw a v .Read (by decide)]; exact hw) v .ReadWrite
  have hwW : XlatW (RV64_Arch_Model.xlatFill a v .ReadWrite) v .Write :=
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
