/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: R-type instructions

`rtype_spec`: the step of an R-type ALU instruction on the fast path. Also the decode facts
(`op_lit`, `f3_lit`, `f7_lit`) and `low_of_op` (an opcode ending in 11 is not compressed).
-/
import LIFTRVSail.Fast_Arch_Proof.FastStep
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

theorem op_lit (w : UInt32) (c : UInt32) (h : opOf w = c) : w.toBitVec.extractLsb 6 0 = c.toBitVec.setWidth 7 := by
  rw [op_eq, h]
theorem f3_lit (w : UInt32) (c : UInt32) (h : f3Of w = c) : w.toBitVec.extractLsb 14 12 = c.toBitVec.setWidth 3 := by
  rw [f3_eq, h]
theorem f7_lit (w : UInt32) (c : UInt32) (h : f7Of w = c) : w.toBitVec.extractLsb 31 25 = c.toBitVec.setWidth 7 := by
  rw [f7_eq, h]

theorem low_of_op (w c : UInt32) (h : opOf w = c) (hc : c &&& 3 = 3) : w &&& 3 = 3 := by
  have e : (w &&& 0x7f) &&& 3 = c &&& 3 := by rw [← h]; rfl
  rw [hc] at e
  refine Eq.trans ?_ e
  apply UInt32.toBitVec_inj.mp
  simp only [UInt32.toBitVec_and, BitVec.and_assoc]
  congr 1

macro "dec_rtype_tac" h1:term:max h2:term:max h3:term:max : tactic => `(tactic| (
  rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
  simp only [op_lit _ _ $h1, f7_lit _ _ $h2, f3_lit _ _ $h3]; rfl))

/-- The step of an R-type ALU instruction on the fast path. -/
theorem rtype_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (op : rop) (f : UInt32 → UInt32 → UInt32) (hf : ∀ a b, rtypeVal op a.toBitVec b.toBitVec = (f a b).toBitVec)
    (hop : opOf (rd32 m.pages m.pc) = 0x33)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
      .RTYPE ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5)
        ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) op) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdOf (rd32 m.pages m.pc))
      (f (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec _ _ (rdOf_lt _)
  rw [execute_RTYPE_eq, rX_bits_view _ m.x h.xsize h.x0 rfl _ (rs1Of_lt _),
    rX_bits_view _ m.x h.xsize h.x0 rfl _ (rs2Of_lt _), hf]

end LIFTRVSail.Fast_Arch_Proof
