/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the invariant and the slow path

- `Inv`: the invariant of `Fast_Engine`'s state: x0 reads 0 (`rget m.x 0 = 0`), the pages in shape (RV32's
  `PagesOK`), and the fields the fast path reads computed from the rest of the machine (`m.k.hot = hotOf m.k.a`).
- `RSpec`: what a step's result must satisfy: the next state keeps `Inv`, and its view is `RV64_Arch_Model`'s driver step
  on the view (the machine and the tick count). RV64's driver step is total, so a step always has a next state.
- `view_ofArch`: `view` undoes `ofArch`, for a machine whose `nextPC` is its pc, whose tick count is 0 or 1, and
  whose memory the pages and the high memory hold.
- `slowF_spec`: **the slow path** (`RV64_Arch_Model`'s own step on the view, then back, with the copy-back of the step's
  bytes) satisfies `RSpec`, for every step: `Arch_Facts`' frame says the step writes memory only at the fold's
  footprint and never at or above 2^32 (`Fast_Arch_Proof/Frame.lean`), and the copy-back writes exactly the
  footprint's bytes below 2^32 (`copyBack_map`).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Frame
import LIFTRV64Sail.Fast_Arch_Proof.Mem
import LIFTRV64Sail.Fast_Arch_Proof.Regs

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-- **The invariant of `Fast_Engine`'s state**: x0 reads 0, the pages in shape, and the fields the fast path reads
are those of the rest of the machine. -/
structure Inv (m : M) : Prop where
  x0 : rget m.x 0 = 0
  pages : PagesOK m.pages
  hot : m.k.hot = hotOf m.k.a

/-- **What a step's result says about the state it came from**: the next state satisfies the invariant, and its view
is `RV64_Arch_Model`'s driver step on the view. -/
def RSpec (m : M) : R → Prop
  | .next pc x pages minstret mcycle mtime mip minc cnt k =>
    let m' : M := ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
    Inv m' ∧ (RV64_Arch_Model.driverStep (view m).1 (view m).2).2 = view m'
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    let m' : M := ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
    Inv m' ∧ (RV64_Arch_Model.driverStep (view m).1 (view m).2).2 = view m'

/-- The view's memory: the pages below 2^32, `K.a`'s memory at and above. -/
theorem view_mem (m : M) : (view m).1.mem = viewMem64 m.pages m.k.a.mem := rfl

/-- The view's tick count is 0 or 1. -/
theorem view_cnt (m : M) : (view m).2 ≤ 1 := by
  unfold view; split <;> omega

/-! ## The way back from `RV64_Arch_Model` -/

/-- **`view` undoes `ofArch`**, for a machine whose `nextPC` is its pc, whose tick count is 0 or 1, and whose memory
is the pages below 2^32 and `hi` above. -/
theorem view_ofArch (pages : Pages) (hi : LIFT.Mem) (a : RV64_Arch_Model.Machine) (n : Nat) (hpc : a.nextPC = a.pc)
    (hn : n ≤ 1) (hmem : viewMem64 pages hi = a.mem) : view (ofArch pages hi a n) = (a, n) := by
  obtain ⟨pc, x, csr, priv, nextPC, minc, rv, ra, tlb, prof, htif, mem⟩ := a
  simp only at hpc hmem
  subst hpc hmem
  unfold view ofArch kOfArch
  simp only [viewX_xOfArch, Prod.mk.injEq, true_and]
  rcases (by omega : n = 0 ∨ n = 1) with rfl | rfl <;> rfl

/-- `ofArch` keeps the invariant, when the pages are in shape. -/
theorem ofArch_inv (pages : Pages) (hi : LIFT.Mem) (a : RV64_Arch_Model.Machine) (n : Nat) (hp : PagesOK pages) :
    Inv (ofArch pages hi a n) :=
  ⟨rget_xOfArch_zero _, hp, rfl⟩

/-! ## The slow path -/

/-- The slow path's next state is `ofArch` of `RV64_Arch_Model`'s step, with the copied-back pages. -/
theorem slowF_eq (m : M) :
    slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k =
      let st := (RV64_Arch_Model.driverStep (view m).1 (view m).2).1
      let a' := (RV64_Arch_Model.driverStep (view m).1 (view m).2).2.1
      let n' := (RV64_Arch_Model.driverStep (view m).1 (view m).2).2.2
      let m' := ofArch (copyBack m.pages ((footList (footprint (view m).1 st)).map fun addr => (addr, ⟨a'.mem addr⟩)))
        m.k.a.mem a' n'
      .nextS m'.pc m'.x m'.pages m'.minstret m'.mcycle m'.mtime m'.mip m'.minc m'.cnt m'.k := by
  obtain ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ := m
  unfold slowF slowA
  dsimp only
  rfl

/-- **The slow path satisfies `RSpec`**, for every step: `RV64_Arch_Model`'s driver step on the view, then `ofArch` with
the footprint's bytes copied back into the pages. -/
theorem slowF_spec (m : M) (h : Inv m) :
    RSpec m (slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  rw [slowF_eq]
  dsimp only [RSpec]
  generalize hv : view m = v
  obtain ⟨a, n⟩ := v
  have ha : a.mem = viewMem64 m.pages m.k.a.mem := by rw [← view_mem, hv]
  have hn : n ≤ 1 := by have := view_cnt m; rw [hv] at this; exact this
  have hfr := Sail_Bridge.driverStep_frame_all a n
  have hhi := Sail_Bridge.driverStep_high a n
  have hpc := driverStep_pc a n
  have hcnt := driverStep_cnt a n hn
  generalize hd : RV64_Arch_Model.driverStep a n = D at hfr hhi hpc hcnt
  obtain ⟨st, a', n'⟩ := D
  simp only at hfr hhi hpc hcnt
  obtain ⟨hpok, hview⟩ := copyBack_map (footList (footprint a st)) (fun addr => (⟨a'.mem addr⟩ : UInt8)) m.pages h.pages
  have hmem : viewMem64 (copyBack m.pages ((footList (footprint a st)).map fun addr => (addr, (⟨a'.mem addr⟩ : UInt8))))
      m.k.a.mem = a'.mem := by
    funext y
    by_cases hy : y < 2 ^ 32
    · rw [viewMem64_lo _ _ hy, hview]
      by_cases hin : y ∈ footList (footprint a st)
      · rw [ite_eq_left ⟨hin, hy⟩]
      · rw [ite_eq_right (fun h' => hin h'.1), hfr y (not_foldIn_of a st y hin), ha, viewMem64_lo _ _ hy]
    · rw [viewMem64_hi _ _ (Nat.le_of_not_lt hy), hhi y (Nat.le_of_not_lt hy), ha,
        viewMem64_hi _ _ (Nat.le_of_not_lt hy)]
  exact ⟨ofArch_inv _ _ _ _ hpok, (view_ofArch _ _ _ _ hpc hcnt hmem).symm⟩

end LIFTRV64Sail.Fast_Arch_Proof
