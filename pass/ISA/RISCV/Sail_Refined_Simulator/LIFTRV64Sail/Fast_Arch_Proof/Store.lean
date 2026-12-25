/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: stores

A store on the fast path translates `rs1 + imm` with `xlW` and, when the result is an aligned plain RAM address,
writes the pages there. The store's term checks the virtual address's alignment and writes through the interface
(`archWrMem`: the translation for a write, then the memory map). Proved here:
- `run_SB` … `run_SD`: each store term's run when the address is aligned and the write succeeds;
- `store_arm`: **a store on the fast path** leaves the new pages: the write is plain RAM with no TLB fill
  (`archWrMem_fast`), and the pages' write is `writeBytes` on the view (`hmem`, from `st_mem_*`: `wr8_view` …
  `wr64_view`, `Mem.lean`, with the low bytes of `rs2`).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Load

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFT.ISem LIFTRV64Sail.ISem LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-- The shape of a store term's run, when the access succeeds: `dat` is the stored value from `rs2`. -/
abbrev StoreRun (t : T64 [.bv 12, .bv 5, .bv 5]) (n : Nat) (dat : BitVec 64 → BitVec (8 * n)) : Prop :=
  ∀ (s : RV64_Arch_Model.Machine) (imm : BitVec 12) (r2 r1 : BitVec 5) (s' : RV64_Arch_Model.Machine),
    (RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) % BitVec.ofNat 64 n = 0#64 →
    archWrMem s n (RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) (dat (RV64_Arch_Model.rX_bits s r2)) = (none, s') →
    archRun t (.cons imm (.cons r2 (.cons r1 .nil))) s = (.Retire_Success, s')

macro "st_run_tac" t:ident : tactic => `(tactic| (
  intro s imm r2 r1 s' h1 h3
  unfold archRun $t:ident
  simp only [Stmt.run, Stmt.exec, Expr.eval, Env.get, archIface, h1, h3, beq_self_eq_true, Bool.not_true,
    Bool.false_eq_true, ite_false]
  rfl))

theorem run_SB : StoreRun sem_SB 1 (fun b => (b.extractLsb' 0 8).setWidth 8) := by st_run_tac sem_SB
theorem run_SH : StoreRun sem_SH 2 (fun b => (b.extractLsb' 0 16).setWidth 16) := by st_run_tac sem_SH
theorem run_SW : StoreRun sem_SW 4 (fun b => (b.extractLsb' 0 32).setWidth 32) := by st_run_tac sem_SW
theorem run_SD : StoreRun sem_SD 8 (fun b => (b.extractLsb' 0 64).setWidth 64) := by st_run_tac sem_SD

/-- **A store on the fast path**: the step leaves the pages `pages'` whose view is the term's write (`hmem`). -/
theorem store_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 12, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (sF (wordAt m)) (.cons (rs2F (wordAt m)) (.cons (rs1F (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (n : Nat) (mask : UInt64)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (dat : BitVec 64 → BitVec (8 * n)) (hrun : StoreRun t n dat)
    (hr : ramOK m.k.hot (xlW m.k.hot m.pages (rget m.x (rs1R (wordAt m)) + sx (immS (wordAt m)))) mask = true)
    (pages' : Pages) (hp : PagesOK pages')
    (hmem : viewMem64 pages' m.k.a.mem = RV64_Arch_Model.writeBytes (viewMem64 m.pages m.k.a.mem)
      (xlW m.k.hot m.pages (rget m.x (rs1R (wordAt m)) + sx (immS (wordAt m)))).toNat n (dat (rget m.x (rs2R (wordAt m))).toBitVec)) :
    RSpec m (fin (m.pc + 4) m.x pages' m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  have hva : (rget m.x (rs1R (wordAt m)) + sx (immS (wordAt m))).toBitVec =
      RV64_Arch_Model.rX_bits (preExec m) (rs1F (wordAt m)) + (sF (wordAt m)).signExtend 64 := by
    rw [UInt64.toBitVec_add, sx_immS, rX_rs1 m h]
  have hne := ramOK_ne _ _ _ hr
  have hs : SameXl m.k.a (preExec m) := ⟨rfl, rfl, rfl, rfl⟩
  obtain ⟨hpal, -, -⟩ := ramOK_al _ _ _ n hw hr
  have h1 := align_va _ _ n (hw_n hw) hpal (xlW_low _ _ _ hne)
  have h3 := archWrMem_fast m h (preExec m) hs m.pages (sameMem_pre m h) _ mask n hw hr (dat (rget m.x (rs2R (wordAt m))).toBitVec)
  rw [hva] at h1 h3
  rw [← rX_rs2 m h] at h3
  apply store_result m h hirq hal hpc hlow i hdec pages' hp
  rw [semOf.sound hsem hA, hrun _ _ _ _ _ h1 h3, rX_rs2 m h, hmem]
  rfl

/-! ## The pages the arms write -/

theorem st_mem_sb (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa b : UInt64)
    (h32 : pa.toUInt32.toNat = pa.toNat) :
    PagesOK (wr8 pages pa.toUInt32 b.toUInt8) ∧ viewMem64 (wr8 pages pa.toUInt32 b.toUInt8) hi =
      RV64_Arch_Model.writeBytes (viewMem64 pages hi) pa.toNat 1 ((b.toBitVec.extractLsb' 0 8).setWidth 8) := by
  obtain ⟨h1, h2⟩ := wr8_view pages hp hi pa.toUInt32 b.toUInt8
  refine ⟨h1, ?_⟩
  rw [h2, h32]
  congr 1
  all_goals (apply BitVec.eq_of_getLsbD_eq; intro i hi'
             simp [UInt64.toBitVec_toUInt8, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb', hi'])

theorem st_mem_sh (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa b : UInt64)
    (h32 : pa.toUInt32.toNat = pa.toNat) (ha : pa.toNat % 2 = 0) :
    PagesOK (wr16 pages pa.toUInt32 b.toUInt32) ∧ viewMem64 (wr16 pages pa.toUInt32 b.toUInt32) hi =
      RV64_Arch_Model.writeBytes (viewMem64 pages hi) pa.toNat 2 ((b.toBitVec.extractLsb' 0 16).setWidth 16) := by
  obtain ⟨h1, h2⟩ := wr16_view pages hp hi pa.toUInt32 (by rw [h32]; exact ha) b.toUInt32
  refine ⟨h1, ?_⟩
  rw [h2, h32]
  congr 1
  all_goals (apply BitVec.eq_of_getLsbD_eq; intro i hi'
             simp [UInt64.toBitVec_toUInt32, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb', hi', show i < 32 by omega])

theorem st_mem_sw (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa b : UInt64)
    (h32 : pa.toUInt32.toNat = pa.toNat) (ha : pa.toNat % 4 = 0) :
    PagesOK (wr32 pages pa.toUInt32 b.toUInt32) ∧ viewMem64 (wr32 pages pa.toUInt32 b.toUInt32) hi =
      RV64_Arch_Model.writeBytes (viewMem64 pages hi) pa.toNat 4 ((b.toBitVec.extractLsb' 0 32).setWidth 32) := by
  obtain ⟨h1, h2⟩ := wr32_view pages hp hi pa.toUInt32 (by rw [h32]; exact ha) b.toUInt32
  refine ⟨h1, ?_⟩
  rw [h2, h32, lo32_eq, BitVec.setWidth_eq]

theorem st_mem_sd (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa b : UInt64)
    (h32 : pa.toUInt32.toNat = pa.toNat) (ha : pa.toNat % 8 = 0) :
    PagesOK (wr64 pages pa.toUInt32 b) ∧ viewMem64 (wr64 pages pa.toUInt32 b) hi =
      RV64_Arch_Model.writeBytes (viewMem64 pages hi) pa.toNat 8 ((b.toBitVec.extractLsb' 0 64).setWidth 64) := by
  obtain ⟨h1, h2⟩ := wr64_view pages hp hi pa.toUInt32 (by rw [h32]; exact ha) b
  refine ⟨h1, ?_⟩
  rw [h2, h32, BitVec.setWidth_eq]
  congr 1
  all_goals (apply BitVec.eq_of_getLsbD_eq; intro i hi'
             simp [BitVec.getLsbD_extractLsb', hi'])

end LIFTRV64Sail.Fast_Arch_Proof
