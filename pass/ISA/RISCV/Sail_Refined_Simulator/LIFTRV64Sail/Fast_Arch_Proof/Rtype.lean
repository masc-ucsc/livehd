/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the arms that write a register

The arms of the fast path whose instruction writes one register and goes on to pc + 4, one lemma per shape of the
instruction's fields (its `ISem` term's context): two registers (`rr_arm`: R-type, the word operations, M and its word
forms), a register and a 12-bit immediate (`ri_arm`: I-type, ADDIW), a register and a 6-bit or 5-bit shift amount
(`sh6_arm`, `sh5_arm`), a 20-bit immediate (`u_arm`: LUI, AUIPC); and FENCE (`fence_arm`, nothing but the pc). Each
takes the decoder's facts (`DecSpec.lean`: `ext_decode` gives the instruction `i`, `semOf i` its term `t` with the
word's fields), the run of the term on any machine (`hrun`: it writes `g` of its operands, by `rfl` for each kind),
and the value lemma (`hf`: the arm's machine-word operation is `g`, `Alu.lean`); `semOf.sound` makes `execute` the
term's run, and `reg_result` (`FastStep.lean`) the step.
-/
import LIFTRV64Sail.Fast_Arch_Proof.Alu

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFT.ISem LIFTRV64Sail.ISem LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-- The word the fast path fetches: `rd32` at the physical pc. -/
abbrev wordAt (m : M) : UInt32 := rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32

theorem rX_pre (m : M) (h : Inv m) (r : Reg) :
    RV64_Arch_Model.rX_bits (preExec m) (r.val.toBitVec.setWidth 5) = (rget m.x r).toBitVec :=
  rX_bits_view _ m.x h.x0 rfl r

theorem rX_rs1 (m : M) (h : Inv m) (w : UInt32) :
    RV64_Arch_Model.rX_bits (preExec m) (rs1F w) = (rget m.x (rs1R w)).toBitVec := by
  rw [← rs1R_f]; exact rX_pre m h _
theorem rX_rs2 (m : M) (h : Inv m) (w : UInt32) :
    RV64_Arch_Model.rX_bits (preExec m) (rs2F w) = (rget m.x (rs2R w)).toBitVec := by
  rw [← rs2R_f]; exact rX_pre m h _

/-- **Two registers**: the term writes `rd` with `g` of the two registers. -/
theorem rr_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 5, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (rs2F (wordAt m)) (.cons (rs1F (wordAt m)) (.cons (rdF (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (f : UInt64 → UInt64 → UInt64) (g : BitVec 64 → BitVec 64 → BitVec 64)
    (hrun : ∀ (s : RV64_Arch_Model.Machine) (r2 r1 rd : BitVec 5), archRun t (.cons r2 (.cons r1 (.cons rd .nil))) s =
      (.Retire_Success, RV64_Arch_Model.wX_bits s rd (g (RV64_Arch_Model.rX_bits s r1) (RV64_Arch_Model.rX_bits s r2))))
    (hf : ∀ a b, (f a b).toBitVec = g a.toBitVec b.toBitVec) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdR (wordAt m)) (f (rget m.x (rs1R (wordAt m))) (rget m.x (rs2R (wordAt m)))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hal hpc hlow i hdec
  rw [semOf.sound hsem hA, hrun, rX_rs1 m h, rX_rs2 m h, ← hf, ← rdR_f]

/-- **A register and a 12-bit immediate**: the term writes `rd` with `g` of the register and the immediate. -/
theorem ri_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 12, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (iF (wordAt m)) (.cons (rs1F (wordAt m)) (.cons (rdF (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (f : UInt64 → UInt32 → UInt64) (g : BitVec 64 → BitVec 12 → BitVec 64)
    (hrun : ∀ (s : RV64_Arch_Model.Machine) (imm : BitVec 12) (r1 rd : BitVec 5),
      archRun t (.cons imm (.cons r1 (.cons rd .nil))) s =
        (.Retire_Success, RV64_Arch_Model.wX_bits s rd (g (RV64_Arch_Model.rX_bits s r1) imm)))
    (hf : ∀ a, (f a (immI (wordAt m))).toBitVec = g a.toBitVec (iF (wordAt m))) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdR (wordAt m)) (f (rget m.x (rs1R (wordAt m))) (immI (wordAt m))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hal hpc hlow i hdec
  rw [semOf.sound hsem hA, hrun, rX_rs1 m h, ← hf, ← rdR_f]

/-- **A register and a 6-bit shift amount** (the immediate shifts). -/
theorem sh6_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 6, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (sh6F (wordAt m)) (.cons (rs1F (wordAt m)) (.cons (rdF (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (f : UInt64 → UInt32 → UInt64) (g : BitVec 64 → BitVec 6 → BitVec 64)
    (hrun : ∀ (s : RV64_Arch_Model.Machine) (sh : BitVec 6) (r1 rd : BitVec 5),
      archRun t (.cons sh (.cons r1 (.cons rd .nil))) s =
        (.Retire_Success, RV64_Arch_Model.wX_bits s rd (g (RV64_Arch_Model.rX_bits s r1) sh)))
    (hf : ∀ a, (f a (sh6Of (wordAt m))).toBitVec = g a.toBitVec (sh6F (wordAt m))) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdR (wordAt m)) (f (rget m.x (rs1R (wordAt m))) (sh6Of (wordAt m))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hal hpc hlow i hdec
  rw [semOf.sound hsem hA, hrun, rX_rs1 m h, ← hf, ← rdR_f]

/-- **A register and a 5-bit shift amount** (the word shifts by an immediate). -/
theorem sh5_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 5, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (rs2F (wordAt m)) (.cons (rs1F (wordAt m)) (.cons (rdF (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (f : UInt64 → UInt32 → UInt64) (g : BitVec 64 → BitVec 5 → BitVec 64)
    (hrun : ∀ (s : RV64_Arch_Model.Machine) (sh r1 rd : BitVec 5),
      archRun t (.cons sh (.cons r1 (.cons rd .nil))) s =
        (.Retire_Success, RV64_Arch_Model.wX_bits s rd (g (RV64_Arch_Model.rX_bits s r1) sh)))
    (hf : ∀ a, (f a (rs2Of (wordAt m))).toBitVec = g a.toBitVec (rs2F (wordAt m))) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdR (wordAt m)) (f (rget m.x (rs1R (wordAt m))) (rs2Of (wordAt m))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hal hpc hlow i hdec
  rw [semOf.sound hsem hA, hrun, rX_rs1 m h, ← hf, ← rdR_f]

/-- **A 20-bit immediate** (LUI, AUIPC): the term writes `rd` with `g` of the pc and the immediate. -/
theorem u_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 20, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (uF (wordAt m)) (.cons (rdF (wordAt m)) .nil)⟩)
    (hA : i.isAMO = false) (v : UInt64) (g : BitVec 64 → BitVec 20 → BitVec 64)
    (hrun : ∀ (s : RV64_Arch_Model.Machine) (imm : BitVec 20) (rd : BitVec 5),
      archRun t (.cons imm (.cons rd .nil)) s = (.Retire_Success, RV64_Arch_Model.wX_bits s rd (g s.pc imm)))
    (hf : v.toBitVec = g m.pc.toBitVec (uF (wordAt m))) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdR (wordAt m)) v) m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hal hpc hlow i hdec
  rw [semOf.sound hsem hA, hrun, show (preExec m).pc = m.pc.toBitVec from rfl, ← hf, ← rdR_f]

/-- **FENCE**: its term retires and changes nothing but the pc. -/
theorem fence_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hw : wordAt m &&& 0xF00FFFFF = 0x0000000F) :
    RSpec m (fin (m.pc + 4) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  obtain ⟨hdec, hsem⟩ := dec_fence (view m).1 _ hw
  apply next_result m h hirq hal hpc (fence_low _ hw) _ hdec
  rw [semOf.sound hsem rfl]; rfl

end LIFTRV64Sail.Fast_Arch_Proof
