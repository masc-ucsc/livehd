/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: the invariant and the slow path

- `Inv`: the invariant of `Fast_Engine`'s state (register entry 0 zero, the pages in shape, the HTIF
  window's bounds those of `tohost`).
- `RSpec`: what a step's result must satisfy: the next state keeps `Inv` and is `RV32_Arch_Model`'s driver step
  on the view; or the state is unchanged and `RV32_Arch_Model` stops.
- `view_ofArch`: `view` undoes `ofArch`, for a state whose `nextPC` is its pc, whose tick count is 0 or
  1, and whose memory the pages hold.
- `slowF_spec`: the slow path (`RV32_Arch_Model`'s own step on the view, then back) satisfies `RSpec`, once for
  every case.
-/
import LIFTRV32Sail.Fast_Arch_Proof.Frame
import LIFTRV32Sail.Fast_Arch_Proof.Mem
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine LIFTRV

/-- The invariant of `Fast_Engine`'s state: register entry 0 zero, the pages in shape, and the HTIF
window's bounds those of `tohost`. (The register file's size, 33, is in its type, `Regs`; before
2026-12-12 it was a field here, `xsize`.) -/
structure Inv (m : M) : Prop where
  x0 : m.x.toArray[0]? = some 0
  pages : PagesOK m.pages
  hb : (m.k.hlo, m.k.hhi) = hBounds m.k.htif.tohost_base

/-- What a step's result says about the state it came from: the next state satisfies the
invariant and is `RV32_Arch_Model`'s driver step on the view; or the state is unchanged and `RV32_Arch_Model` stops. -/
def RSpec (m : M) : R → Prop
  | .next pc x pages minstret mcycle mtime mip minc cnt k =>
    let m' : M := ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
    Inv m' ∧ RV32_Arch_Model.driverStep (view m).1 (view m).2 = some (view m')
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    let m' : M := ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
    Inv m' ∧ RV32_Arch_Model.driverStep (view m).1 (view m).2 = some (view m')
  | .stop pc x pages minstret mcycle mtime mip minc cnt k =>
    (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ : M) = m ∧
      RV32_Arch_Model.driverStep (view m).1 (view m).2 = none

/-! ## The copy-back -/

theorem toUInt32_toNat (a : Nat) (h : a < 2 ^ 32) : a.toUInt32.toNat = a := by
  rw [Nat.toUInt32_eq, UInt32.toNat_ofNat']; exact Nat.mod_eq_of_lt h

theorem copyBack_cons (pages : Pages) (w : Nat × UInt8) (ws : List (Nat × UInt8)) :
    copyBack pages (w :: ws) = copyBack (if w.1 < 2 ^ 32 then wr8 pages w.1.toUInt32 w.2 else pages) ws := rfl

/-- The copy-back of `g`'s bytes at the addresses `fp`. -/
theorem copyBack_map (fp : List Nat) (g : Nat → UInt8) (pages : Pages) (hp : PagesOK pages) :
    PagesOK (copyBack pages (fp.map fun x => (x, g x))) ∧
    ∀ y, viewMem (copyBack pages (fp.map fun x => (x, g x))) y =
      if y ∈ fp ∧ y < 2 ^ 32 then (g y).toBitVec else viewMem pages y := by
  induction fp generalizing pages with
  | nil => exact ⟨hp, fun y => by simp [copyBack]⟩
  | cons x xs ih =>
    simp only [List.map_cons, copyBack_cons]
    by_cases hx : x < 2 ^ 32
    · simp only [hx, ↓reduceIte]
      obtain ⟨h1, h2⟩ := ih (wr8 pages x.toUInt32 (g x)) (pagesOK_wr8 _ hp _ _)
      refine ⟨h1, fun y => ?_⟩
      rw [h2, viewMem_wr8 _ hp, toUInt32_toNat _ hx]
      unfold LIFT.Mem.write
      by_cases hyx : y = x
      · subst hyx; by_cases hm : y ∈ xs <;> simp [hm, hx]
      · simp [hyx]
    · simp only [hx, ↓reduceIte]
      obtain ⟨h1, h2⟩ := ih pages hp
      refine ⟨h1, fun y => ?_⟩
      rw [h2]
      by_cases hyx : y = x
      · subst hyx; simp [hx]
      · simp [hyx]

/-! ## The registers -/

theorem viewX_xOfArch (f : Fin 32 → BitVec 32) : viewX (xOfArch f) = f := by
  funext i
  unfold viewX xOfArch
  by_cases hi : i.val = 0
  · simp only [hi, ↓reduceIte, Array.getElem?_ofFn]
    have : i = 0 := Fin.ext hi
    subst this; rfl
  · simp only [hi, ↓reduceIte, Array.getElem?_ofFn, i.isLt, Nat.lt_succ_of_lt, ↓reduceDIte]
    have : ¬ i.val = 32 := by omega
    simp only [this, ↓reduceDIte, Option.getD_some]

theorem xOfArch_size (f : Fin 32 → BitVec 32) : (xOfArch f).size = 33 := rfl

theorem xOfArch_zero (f : Fin 32 → BitVec 32) : (xOfArch f).toArray[0]? = some 0 := by
  simp [xOfArch]


/-! ## The way back from `RV32_Arch_Model` -/

/-- `view` undoes `ofArch`, for a state whose `nextPC` is its pc, whose tick count is 0 or 1, whose
memory the pages hold, and whose platform is route 1's (`Platform.lift`, the one `view` gives). -/
theorem view_ofArch (pages : Pages) (a : RV32_Arch_Model.Machine) (n : Nat) (hpc : a.nextPC = a.pc) (hn : n ≤ 1)
    (hmem : viewMem pages = a.mem) (hplat : a.plat = RV32_Arch_Model.Platform.lift) : view (ofArch pages a n) = (a, n) := by
  obtain ⟨⟨pc, x, csr, priv⟩, nextPC, minc, htif, mem, plat⟩ := a
  simp only at hpc hmem hplat
  subst hpc hmem hplat
  unfold view ofArch
  simp only [viewX_xOfArch, Prod.mk.injEq]
  refine ⟨rfl, ?_⟩
  rcases (by omega : n = 0 ∨ n = 1) with rfl | rfl <;> rfl

theorem kOfArch_hb (a : RV32_Arch_Model.Machine) : ((kOfArch a).hlo, (kOfArch a).hhi) = hBounds (kOfArch a).htif.tohost_base := rfl

/-- The slow path: `RV32_Arch_Model`'s own step on the view, and back. -/
theorem slowF_spec (m : M) (h : Inv m) :
    RSpec m (slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  obtain ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ := m
  unfold slowF slowA
  dsimp only
  split
  · rename_i hd
    split at hd
    · rename_i hds; exact ⟨rfl, hds⟩
    · simp at hd
  · rename_i o hd
    split at hd
    · simp at hd
    · rename_i a' n' hds
      simp only [Option.some.injEq] at hd
      subst hd
      have hn : (view ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩).2 ≤ 1 := by
        simp only [view]; split <;> omega
      generalize hv : view ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ = v at hds hn ⊢
      obtain ⟨hframe, hpc, hcnt⟩ := driverStep_frame _ a' _ n' hds
      have hvm : v.1.mem = viewMem pages := by rw [← hv]; rfl
      obtain ⟨hpok, hview⟩ := copyBack_map (footprint v.1) (fun addr => ⟨a'.mem addr⟩) pages h.pages
      have hmem : viewMem (copyBack pages ((footprint v.1).map fun addr => (addr, ⟨a'.mem addr⟩))) = a'.mem := by
        funext y
        rw [hview]
        split
        · rfl
        · rename_i hy
          have : y ∉ footprint v.1 ∨ 2 ^ 32 ≤ y := by
            by_cases hy1 : y ∈ footprint v.1
            · exact .inr (Nat.le_of_not_lt fun hlt => hy ⟨hy1, hlt⟩)
            · exact .inl hy1
          rw [hframe y this, hvm]
      refine ⟨⟨xOfArch_zero _, hpok, rfl⟩, ?_⟩
      show _ = some (view (ofArch _ a' n'))
      have hplat : a'.plat = RV32_Arch_Model.Platform.lift := by
        rw [driverStep_plat _ _ _ _ hds, ← hv]; rfl
      rw [view_ofArch _ _ _ hpc (hcnt hn) hmem hplat, hv]
      exact hds

end LIFTRV32Sail.Fast_Arch_Proof
