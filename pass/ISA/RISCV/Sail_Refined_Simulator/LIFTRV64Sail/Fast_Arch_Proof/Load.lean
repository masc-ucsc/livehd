/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: loads

A load on the fast path translates `rs1 + imm` with `xlR` (Bare, or a hit of the software TLB) and, when the result is
an aligned plain RAM address (`ramOK`), reads the pages there. The load's term checks the virtual address's alignment,
writes the TLB fill (`xlatRCsr`), reads through the interface (`archRdMem`), and writes `rd`. Proved here:
- `xlR_low`, `xlW_low`: the translation keeps the page offset (so the virtual address is aligned when the physical one
  is);
- `run_LB` … `run_LWU`: each load term's run when the address is aligned, the fill changes nothing and the read gives
  `v`;
- `load_arm`: **a load on the fast path** writes `rd` with the read's value: the fill is no change (`xlatFill_R`), the
  read is plain RAM (`archRdMem_fast`), and the arm's value is the term's (`hval`, from `ld_val_*`: the pages' read is
  `readBytes` of the view, `Bytes.lean`, sign- or zero-extended).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Branch

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFT.ISem LIFTRV64Sail.ISem LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-! ## The page offset -/

theorem look4_low (tags pas : Vector UInt64 64) (bit va : UInt64) (hne : look4 tags pas bit va ≠ 0) :
    (look4 tags pas bit va).toNat % 4096 = va.toNat % 4096 := by
  unfold look4 at hne ⊢
  dsimp only at hne ⊢
  split
  · split
    · rw [UInt64.toNat_or, low_toNat, or_low _ _ (mask_mod _) (Nat.mod_lt _ (by decide))]
      have := mask_mod (pas.uget (slot va) (slot_lt va))
      omega
    · exact absurd (by simp_all) hne
  · exact absurd (by simp_all) hne

/-- The superpage's address has the page offset of the virtual address (its offset mask covers the low 12 bits). -/
theorem lookSP_low (s : Sp) (pages : Pages) (bit va : UInt64) (hne : lookSP s pages bit va ≠ 0) :
    (lookSP s pages bit va).toNat % 4096 = va.toNat % 4096 := by
  unfold lookSP at hne ⊢
  split
  · have e : ((s.base &&& ~~~(s.off ||| 0xFFF)) ||| (va &&& (s.off ||| 0xFFF))) &&& 0xFFF = va &&& 0xFFF := by
      apply u64_ext; intro i hi
      have t : ∀ i < 64, (0xFFF : UInt64).toBitVec.getLsbD i = decide (i < 12) := by decide
      simp only [UInt64.toBitVec_or, UInt64.toBitVec_and, UInt64.toBitVec_not, BitVec.getLsbD_or,
        BitVec.getLsbD_and, BitVec.getLsbD_not, t i hi]
      by_cases h12 : i < 12 <;> simp [h12]
    have h1 := congrArg UInt64.toNat e
    rw [low_toNat, low_toNat] at h1
    exact h1
  · exact absurd (by simp_all) hne

theorem look_low (tags pas : Vector UInt64 64) (sp : Sp) (pages : Pages) (bit va : UInt64)
    (hne : look tags pas sp pages bit va ≠ 0) : (look tags pas sp pages bit va).toNat % 4096 = va.toNat % 4096 := by
  rcases look_cases tags pas sp pages bit va hne with ⟨h4, heq⟩ | ⟨-, heq⟩
  · rw [heq]; exact look4_low _ _ _ _ h4
  · rw [heq] at hne ⊢; exact lookSP_low _ _ _ _ hne

theorem xlR_low (hh : Hot) (pages : Pages) (va : UInt64) (hne : xlR hh pages va ≠ 0) :
    (xlR hh pages va).toNat % 4096 = va.toNat % 4096 := by
  unfold xlR at hne ⊢
  split
  · rfl
  · rename_i hb
    simp only [hb, Bool.false_eq_true, ite_false] at hne
    exact look_low _ _ _ _ _ _ hne

theorem xlW_low (hh : Hot) (pages : Pages) (va : UInt64) (hne : xlW hh pages va ≠ 0) :
    (xlW hh pages va).toNat % 4096 = va.toNat % 4096 := by
  unfold xlW at hne ⊢
  split
  · rfl
  · rename_i hb
    simp only [hb, Bool.false_eq_true, ite_false] at hne
    exact look_low _ _ _ _ _ _ hne

/-- The term's alignment test on the virtual address, from the physical address's (same page offset). -/
theorem align_va (va pa : UInt64) (n : Nat) (hn : n = 1 ∨ n = 2 ∨ n = 4 ∨ n = 8) (hpa : pa.toNat % n = 0)
    (hlow : pa.toNat % 4096 = va.toNat % 4096) : va.toBitVec % BitVec.ofNat 64 n = 0#64 := by
  have hva : va.toNat % n = 0 := by rcases hn with rfl | rfl | rfl | rfl <;> omega
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_umod, BitVec.toNat_ofNat, UInt64.toNat_toBitVec,
    Nat.mod_eq_of_lt (show n < 2 ^ 64 by rcases hn with rfl | rfl | rfl | rfl <;> decide)]
  simpa using hva

theorem wrcsr_xlatR (s : RV64_Arch_Model.Machine) (v : BitVec 64) : archWrCsr s xlatRCsr v = RV64_Arch_Model.xlatFill s v .Read :=
  rfl

theorem hw_n {n : Nat} {mask : UInt64}
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7)) :
    n = 1 ∨ n = 2 ∨ n = 4 ∨ n = 8 := by
  rcases hw with ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ <;> simp

/-! ## The load terms -/

macro "ld_run_tac" t:ident : tactic => `(tactic| (
  intro s imm r1 rd v h1 h2 h3
  unfold archRun $t:ident
  simp only [Stmt.run, Stmt.exec, Expr.eval, Env.get, archIface, h1, h2, h3, beq_self_eq_true, Bool.not_true,
    Bool.false_eq_true, ite_false]
  rfl))

/-- The shape of a load term's run, when the access succeeds. -/
abbrev LoadRun (t : T64 [.bv 12, .bv 5, .bv 5]) (n : Nat) (ext : BitVec (8 * n) → BitVec 64) : Prop :=
  ∀ (s : RV64_Arch_Model.Machine) (imm : BitVec 12) (r1 rd : BitVec 5) (v : BitVec (8 * n)),
    (RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) % BitVec.ofNat 64 n = 0#64 →
    archWrCsr s xlatRCsr (RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) = s →
    archRdMem s n (RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) = .ok v →
    archRun t (.cons imm (.cons r1 (.cons rd .nil))) s = (.Retire_Success, RV64_Arch_Model.wX_bits s rd (ext v))

theorem run_LB : LoadRun sem_LB 1 (fun v => v.signExtend 64) := by ld_run_tac sem_LB
theorem run_LH : LoadRun sem_LH 2 (fun v => v.signExtend 64) := by ld_run_tac sem_LH
theorem run_LW : LoadRun sem_LW 4 (fun v => v.signExtend 64) := by ld_run_tac sem_LW
theorem run_LD : LoadRun sem_LD 8 (fun v => v.signExtend 64) := by ld_run_tac sem_LD
theorem run_LBU : LoadRun sem_LBU 1 (fun v => v.setWidth 64) := by ld_run_tac sem_LBU
theorem run_LHU : LoadRun sem_LHU 2 (fun v => v.setWidth 64) := by ld_run_tac sem_LHU
theorem run_LWU : LoadRun sem_LWU 4 (fun v => v.setWidth 64) := by ld_run_tac sem_LWU

/-- **A load on the fast path**: `rd` gets the value the arm reads (`hval`: the term's value of the read). -/
theorem load_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 12, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (iF (wordAt m)) (.cons (rs1F (wordAt m)) (.cons (rdF (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (n : Nat) (mask : UInt64)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (ext : BitVec (8 * n) → BitVec 64) (hrun : LoadRun t n ext)
    (hr : ramOK m.k.hot (xlR m.k.hot m.pages (rget m.x (rs1R (wordAt m)) + sx (immI (wordAt m)))) mask = true)
    (val : UInt64)
    (hval : val.toBitVec = ext (RV64_Arch_Model.readBytes (viewMem64 m.pages m.k.a.mem) n
      (xlR m.k.hot m.pages (rget m.x (rs1R (wordAt m)) + sx (immI (wordAt m)))).toNat)) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdR (wordAt m)) val) m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  have hva : (rget m.x (rs1R (wordAt m)) + sx (immI (wordAt m))).toBitVec =
      RV64_Arch_Model.rX_bits (preExec m) (rs1F (wordAt m)) + (iF (wordAt m)).signExtend 64 := by
    rw [UInt64.toBitVec_add, sx_immI, rX_rs1 m h]
  have hne := ramOK_ne _ _ _ hr
  have hs : SameXl m.k.a (preExec m) := ⟨rfl, rfl, rfl, rfl⟩
  obtain ⟨hpal, -, -⟩ := ramOK_al _ _ _ n hw hr
  have h1 := align_va _ _ n (hw_n hw) hpal (xlR_low _ _ _ hne)
  have h2 := xlatFill_R m h (preExec m) hs m.pages (sameMem_pre m h) _ hne
  have h3 := archRdMem_fast m h (preExec m) hs m.pages (sameMem_pre m h) _ mask n hw hr
  rw [hva] at h1 h2 h3
  rw [← wrcsr_xlatR] at h2
  apply reg_result m h hirq hal hpc hlow i hdec
  rw [semOf.sound hsem hA, hrun _ _ _ _ _ h1 h2 h3, ← rdR_f, hval]
  rfl

/-! ## The values the arms read -/

theorem ld_val_lb (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa : UInt64) (h32 : pa.toUInt32.toNat = pa.toNat) :
    (sext8 (rd8 pages pa.toUInt32)).toBitVec = (RV64_Arch_Model.readBytes (viewMem64 pages hi) 1 pa.toNat).signExtend 64 := by
  rw [sext8_eq, rd8_view pages hp hi, h32]
theorem ld_val_lbu (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa : UInt64) (h32 : pa.toUInt32.toNat = pa.toNat) :
    (rd8 pages pa.toUInt32).toUInt64.toBitVec = (RV64_Arch_Model.readBytes (viewMem64 pages hi) 1 pa.toNat).setWidth 64 := by
  rw [UInt8.toBitVec_toUInt64, rd8_view pages hp hi, h32]
theorem ld_val_lh (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa : UInt64) (h32 : pa.toUInt32.toNat = pa.toNat)
    (ha : pa.toNat % 2 = 0) :
    (sext16 (rd16 pages pa.toUInt32)).toBitVec = (RV64_Arch_Model.readBytes (viewMem64 pages hi) 2 pa.toNat).signExtend 64 := by
  rw [sext16_eq, rd16_view pages hp hi _ (by rw [h32]; exact ha), h32]
theorem ld_val_lhu (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa : UInt64) (h32 : pa.toUInt32.toNat = pa.toNat)
    (ha : pa.toNat % 2 = 0) :
    (rd16 pages pa.toUInt32).toUInt64.toBitVec = (RV64_Arch_Model.readBytes (viewMem64 pages hi) 2 pa.toNat).setWidth 64 := by
  rw [UInt16.toBitVec_toUInt64, rd16_view pages hp hi _ (by rw [h32]; exact ha), h32]
theorem ld_val_lw (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa : UInt64) (h32 : pa.toUInt32.toNat = pa.toNat)
    (ha : pa.toNat % 4 = 0) :
    (sx (rd32 pages pa.toUInt32)).toBitVec = (RV64_Arch_Model.readBytes (viewMem64 pages hi) 4 pa.toNat).signExtend 64 := by
  rw [sx_eq, rd32_view pages hp hi _ (by rw [h32]; exact ha), h32]
theorem ld_val_lwu (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa : UInt64) (h32 : pa.toUInt32.toNat = pa.toNat)
    (ha : pa.toNat % 4 = 0) :
    (rd32 pages pa.toUInt32).toUInt64.toBitVec = (RV64_Arch_Model.readBytes (viewMem64 pages hi) 4 pa.toNat).setWidth 64 := by
  rw [UInt32.toBitVec_toUInt64, rd32_view pages hp hi _ (by rw [h32]; exact ha), h32]
theorem ld_val_ld (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (pa : UInt64) (h32 : pa.toUInt32.toNat = pa.toNat)
    (ha : pa.toNat % 8 = 0) :
    (rd64 pages pa.toUInt32).toBitVec = (RV64_Arch_Model.readBytes (viewMem64 pages hi) 8 pa.toNat).signExtend 64 := by
  rw [rd64_view pages hp hi _ (by rw [h32]; exact ha), h32, BitVec.signExtend_eq]

end LIFTRV64Sail.Fast_Arch_Proof
