/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: a step on the fast path

`fast_retire`: a step on the fast path, from what its instruction does on `Arch_Model`: the fetch reads
the word, it decodes to the instruction, and the instruction retires leaving `afterExec`.
`reg_result`: the same for an instruction that writes a register and goes on to pc + 4.
-/
import LIFTRVSail.Fast_Arch_Proof.Alu
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

theorem pc4_toBitVec (p : UInt32) : (p + 4).toBitVec = p.toBitVec + 4#32 := by
  rw [UInt32.toBitVec_add]; rfl

/-- The machine the fast path's instructions run on, after `set_next_pc`. -/
abbrev preExec (m : M) : Machine :=
  set_next_pc { (view m).1 with minstret_increment := should_inc_minstret (view m).1 (view m).1.priv }
    ((view m).1.pc + 4#32)

/-- A step on the fast path, from what its instruction does on `Arch_Model`: the fetch reads `w`, which
decodes to `i`, and `i` retires leaving `afterExec … pc' x' pages'`. -/
theorem fast_retire (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (hlow : rd32 m.pages m.pc &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = i)
    (pc' : UInt32) (x' : Array UInt32) (pages' : Pages) (hx1 : x'.size = 33) (hx2 : x'[0]? = some 0)
    (hp : PagesOK pages')
    (hx : execute (preExec m) i = (.Retire_Success, afterExec (view m).1 pc' x' pages')) :
    RSpec m (fin pc' x' pages' m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fin_rspec m h pc' x' pages' hx1 hx2 hp
  apply driverStep_retire _ _ (rd32 m.pages m.pc).toBitVec _ (noIrq_dispatch m hirq _ rfl) (fetch_fast m h hpc hlow)
  rw [hdec]; exact hx

/-- An instruction that writes register `rd` with `v` and goes on to pc + 4. -/
theorem reg_result (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (hlow : rd32 m.pages m.pc &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = i) (rd v : UInt32) (hrd : rd.toNat < 32)
    (hx : execute (preExec m) i = (RETIRE_SUCCESS, wX_bits (preExec m) (rd.toBitVec.setWidth 5) v.toBitVec)) :
    RSpec m (fin (m.pc + 4) (rset m.x rd v) m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply fast_retire m h hirq hpc hlow i hdec _ _ _ (rset_size _ h.xsize _ _ hrd) (rset_zero _ h.xsize h.x0 _ _ hrd)
    h.pages
  rw [hx, wX_bits_view _ m.x h.xsize rfl rd hrd v]
  simp only [afterExec, preExec, set_next_pc, view, pc4_toBitVec]

end LIFTRVSail.Fast_Arch_Proof
