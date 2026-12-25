/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: a step on the fast path

`fast_retire`: a step on the fast path satisfies `RSpec`, from what its instruction does on `RV64_Arch_Model`: under the
fast path's guards (no interrupt can be taken, the pc 4-aligned, its fetch translation a plain RAM address, the word
not compressed), the fetch reads the word (`fetch_fast`), it decodes to the instruction, and the instruction, run on
the machine after `set_next_pc` (`preExec`), retires leaving `afterExec … pc' x' pages'`. So each arm's proof is
"the instruction retires with this machine". The common shapes:
- `reg_result`: it writes register `rd` with `v` and goes on to pc + 4;
- `store_result`: it writes memory (the new pages) and goes on to pc + 4;
- `next_result`: it changes nothing but the pc, which goes on to pc + 4 (a branch not taken, FENCE);
- `branch_result`: it changes nothing but the pc, which goes to `t` (a branch taken);
- `jump_result`: it writes register `rd` with `v` and the pc goes to `t` (JAL, JALR).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Map

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV RV64_Arch_Model LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

theorem pc4_toBitVec (p : UInt64) : (p + 4).toBitVec = p.toBitVec + 4#64 := by
  rw [UInt64.toBitVec_add]; rfl

/-- **The machine the fast path's instructions run on**: the view, with `minstret_increment` set as `try_step` sets
it, after `set_next_pc` to pc + 4. -/
abbrev preExec (m : M) : Machine :=
  set_next_pc { (view m).1 with minstret_increment := should_inc_minstret (view m).1 (view m).1.priv }
    ((view m).1.pc + 4#64)

/-- The machine the instructions run on has the state's pages as its memory (what the superpage's walk reads). -/
theorem sameMem_pre (m : M) (h : Inv m) : SameMem m.k.a (preExec m) m.pages := ⟨h.pages, ⟨_, rfl⟩, rfl⟩

/-- **A step on the fast path**, from what its instruction does on `RV64_Arch_Model`: the fetch reads the word at the
physical pc, which decodes to `i`, and `i` retires leaving `afterExec … pc' x' pages'`. -/
theorem fast_retire (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true)
    (hlow : rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32 &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32).toBitVec = i)
    (pc' : UInt64) (x' : Regs) (pages' : Pages) (hx0 : rget x' 0 = 0) (hp : PagesOK pages')
    (hx : execute (preExec m) i = (.Retire_Success, afterExec (view m).1 pc' x' pages')) :
    RSpec m (fin pc' x' pages' m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fin_rspec m h pc' x' pages' hx0 hp
  apply driverStep_retire _ _ _ _ (noIrq_dispatch m h hirq) (fetch_fast m h hal hpc hlow)
  rw [hdec]; exact hx

/-- An instruction that writes register `rd` with `v` and goes on to pc + 4. -/
theorem reg_result (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true)
    (hlow : rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32 &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32).toBitVec = i) (rd : Reg) (v : UInt64)
    (hx : execute (preExec m) i = (.Retire_Success, wX_bits (preExec m) (rd.val.toBitVec.setWidth 5) v.toBitVec)) :
    RSpec m (fin (m.pc + 4) (rset m.x rd v) m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hal hpc hlow i hdec _ _ _ (by rw [rget_rset_zero]; exact h.x0) h.pages
  rw [hx, wX_bits_view _ m.x rfl rd v]
  simp only [afterExec, preExec, set_next_pc, view, pc4_toBitVec, viewMem64_viewMem64]

/-- An instruction that writes memory (the new pages `pages'`) and goes on to pc + 4. -/
theorem store_result (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true)
    (hlow : rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32 &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32).toBitVec = i) (pages' : Pages)
    (hp : PagesOK pages')
    (hx : execute (preExec m) i = (.Retire_Success, { preExec m with mem := viewMem64 pages' m.k.a.mem })) :
    RSpec m (fin (m.pc + 4) m.x pages' m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hal hpc hlow i hdec _ _ _ h.x0 hp
  rw [hx]
  simp only [afterExec, preExec, set_next_pc, view, pc4_toBitVec, viewMem64_viewMem64]

/-- An instruction that changes nothing but the pc, which goes on to pc + 4. -/
theorem next_result (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true)
    (hlow : rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32 &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32).toBitVec = i)
    (hx : execute (preExec m) i = (.Retire_Success, preExec m)) :
    RSpec m (fin (m.pc + 4) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hal hpc hlow i hdec _ _ _ h.x0 h.pages
  rw [hx]
  simp only [afterExec, preExec, set_next_pc, view, pc4_toBitVec, viewMem64_viewMem64]

/-- An instruction that changes nothing but the pc, which goes to `t`. -/
theorem branch_result (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true)
    (hlow : rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32 &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32).toBitVec = i) (t : UInt64)
    (hx : execute (preExec m) i = (.Retire_Success, set_next_pc (preExec m) t.toBitVec)) :
    RSpec m (fin t m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hal hpc hlow i hdec _ _ _ h.x0 h.pages
  rw [hx]
  simp only [afterExec, preExec, set_next_pc, view, viewMem64_viewMem64]

/-- An instruction that writes register `rd` with `v` and sends the pc to `t`. -/
theorem jump_result (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true)
    (hlow : rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32 &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32).toBitVec = i) (rd : Reg) (v t : UInt64)
    (hx : execute (preExec m) i =
      (.Retire_Success, set_next_pc (wX_bits (preExec m) (rd.val.toBitVec.setWidth 5) v.toBitVec) t.toBitVec)) :
    RSpec m (fin t (rset m.x rd v) m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hal hpc hlow i hdec _ _ _ (by rw [rget_rset_zero]; exact h.x0) h.pages
  rw [hx, wX_bits_view _ m.x rfl rd v]
  simp only [afterExec, preExec, set_next_pc, view, viewMem64_viewMem64]

end LIFTRV64Sail.Fast_Arch_Proof
