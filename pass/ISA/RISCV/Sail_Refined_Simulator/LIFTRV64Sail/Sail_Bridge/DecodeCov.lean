/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the decoders make only kinds

The step (`StepRun.lean`) executes the instruction `RV64_Arch_Model`'s decoders return, and the per-instruction theorem
(`Exec.lean`) covers the 136 kinds of `semOf`'s and `semOfC`'s tables (`covered`). This module proves that every
instruction the decoders return is one of them, with an even offset for a JAL or a branch (`decCov : DecCov`):
- `RV64_Arch_Model.ext_decode` on every word whose low bits are 0b11 (`decode_ok`): a case on the 32 opcodes, then on the
  fields the opcode's `match` compares (funct3; funct5 for the AMOs), the decoder evaluated on each case by `simp`
  and the dispatch by `rfl`; the `if`s left (on funct7, a register field, `misa`) are split;
- `RV64_Arch_Model.ext_decode_compressed` on every parcel (`decodeC_ok`): a case on op and funct3 (and on bits 11..10 and
  6..5 for the arithmetic group).
Splitting a `match` on bit-vector literals directly is slow; fixing the field first and letting `simp` evaluate the
`match` is fast.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.DecDefs
import LIFTRV64Sail.Sail_Bridge.DecodeBase

set_option linter.unusedSimpArgs false
set_option maxRecDepth 4000
set_option maxHeartbeats 40000000

namespace LIFTRV64Sail.Sail_Bridge

open LIFT.ISem
open LIFTRV64Sail.ISem (semOf semOfC)

/-- The decoder's output on `w` is a kind with an even jump offset. -/
def DecW (m : RV64_Arch_Model.Machine) (w : BitVec 32) : Prop :=
  covered (RV64_Arch_Model.ext_decode m w) ∧ offsetEven (RV64_Arch_Model.ext_decode m w)

/-- The compressed decoder's output on `h` is a kind (no JAL or branch). -/
def DecC (h : BitVec 16) : Prop :=
  covered (RV64_Arch_Model.ext_decode_compressed h) ∧ offsetEven (RV64_Arch_Model.ext_decode_compressed h)

theorem semOf_MUL (r2 r1 rd : BitVec 5) (f : BitVec 3) :
    (semOf (.MUL r2 r1 rd (RV64_Arch_Model.encdec_mul_op_backwards f))).isSome = true := by
  unfold RV64_Arch_Model.encdec_mul_op_backwards; split <;> rfl

theorem semOf_CSRReg (c : BitVec 12) (r d : BitVec 5) (op : RV64_Arch_Model.csrop) :
    (semOf (.CSRReg c r d op)).isSome = true := by
  cases op <;> rfl

theorem semOf_CSRImm (c : BitVec 12) (r d : BitVec 5) (op : RV64_Arch_Model.csrop) :
    (semOf (.CSRImm c r d op)).isSome = true := by
  cases op <;> rfl

/-- A leaf: the instruction is in a table (`rfl` evaluates the dispatch). -/
macro "cov_close" : tactic => `(tactic| first
    | exact ⟨Or.inl rfl, True.intro⟩
    | exact ⟨Or.inr rfl, True.intro⟩
    | exact ⟨Or.inl rfl, append_zero_lsb _⟩
    | exact ⟨Or.inl (semOf_MUL _ _ _ _), True.intro⟩
    | exact ⟨Or.inl (semOf_CSRReg _ _ _ _), True.intro⟩
    | exact ⟨Or.inl (semOf_CSRImm _ _ _ _), True.intro⟩
    | (exfalso; simp_all))

set_option hygiene false in
/-- Evaluate the decoder on a case (every hypothesis fixes a field), split the `if`s left, close the leaves. -/
macro "cov_leaf" : tactic => `(tactic| (
  simp only [DecW, DecC, RV64_Arch_Model.ext_decode, RV64_Arch_Model.ext_decode_compressed, BitVec.reduceBEq, Nat.reduceBEq,
    beq_self_eq_true, ↓reduceIte, Bool.false_eq_true, ite_false, ite_true, Bool.not_true, Bool.not_false, *]
  repeat' split
  all_goals cov_close))

set_option hygiene false in
/-- An opcode the decoder does not know: the `match`'s last case, `ILLEGAL` (evaluated by `rfl`). -/
macro "cov_ill" : tactic => `(tactic| (
  have e : RV64_Arch_Model.ext_decode m w = .ILLEGAL w := by
    unfold RV64_Arch_Model.ext_decode; rw [hop]; rfl
  rw [DecW, e]; exact ⟨Or.inl rfl, True.intro⟩))

set_option hygiene false in
/-- Evaluate the decoder on a case and close the leaf, with no split. -/
macro "cov_ns" : tactic => `(tactic| (
  simp only [DecW, DecC, RV64_Arch_Model.ext_decode, RV64_Arch_Model.ext_decode_compressed, *]
  cov_close))

set_option hygiene false in
macro "f3c" : tactic => `(tactic| rcases Dec.bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

set_option hygiene false in
macro "f5c" : tactic => `(tactic| rcases Dec.bv5_cases (w.extractLsb 31 27) with
  h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 |
  h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5)

/-- **The base decoder makes only kinds**, on every word whose low bits are 0b11. -/
theorem decode_ok (m : RV64_Arch_Model.Machine) (w : BitVec 32) (h11 : w.extractLsb 1 0 = 0b11#2) : DecW m w := by
  have hop : (w.extractLsb 6 0).extractLsb 1 0 = 3#2 := by
    rw [← h11]; bv_fields64
  rcases Dec.op_cases (w.extractLsb 6 0) hop with
    hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop |
    hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop
  · f3c <;> cov_leaf
  · cov_ill
  · cov_ill
  · cov_leaf
  · f3c <;> cov_leaf
  · cov_leaf
  · f3c <;> cov_leaf
  · cov_ill
  · f3c <;> cov_leaf
  · cov_ill
  · cov_ill
  · rcases Dec.bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf
    · cov_leaf
    · cov_leaf
    · f5c <;> cov_leaf
    · f5c <;> cov_leaf
    · cov_leaf
    · cov_leaf
    · cov_leaf
    · cov_leaf
  · f3c <;> cov_leaf
  · cov_leaf
  · f3c <;> cov_leaf
  · cov_ill
  · cov_ill
  · cov_ill
  · cov_ill
  · cov_ill
  · cov_ill
  · cov_ill
  · cov_ill
  · cov_ill
  · f3c <;> cov_leaf
  · cov_leaf
  · cov_ill
  · cov_leaf
  · f3c <;> cov_leaf
  · cov_ill
  · cov_ill
  · cov_ill

/-- **The compressed decoder makes only kinds**, on every parcel. -/
theorem decodeC_ok (w : BitVec 16) : DecC w := by
  rcases Dec.bv2_cases (w.extractLsb 1 0) with ho | ho | ho | ho
  · rcases Dec.bv3_cases (w.extractLsb 15 13) with hf | hf | hf | hf | hf | hf | hf | hf <;> cov_leaf
  · rcases Dec.bv3_cases (w.extractLsb 15 13) with hf | hf | hf | hf | hf | hf | hf | hf
    · cov_leaf
    · cov_leaf
    · cov_leaf
    · cov_leaf
    · rcases Dec.bv2_cases (w.extractLsb 11 10) with h1 | h1 | h1 | h1 <;>
        rcases Dec.bv2_cases (w.extractLsb 6 5) with h2 | h2 | h2 | h2 <;> cov_leaf
    · cov_leaf
    · cov_leaf
    · cov_leaf
  · rcases Dec.bv3_cases (w.extractLsb 15 13) with hf | hf | hf | hf | hf | hf | hf | hf <;> cov_leaf
  · cov_leaf

/-- **The decoders' coverage**, what the step needs (`DecCov`). -/
theorem decCov : DecCov where
  base := decode_ok
  cmp := decodeC_ok

end LIFTRV64Sail.Sail_Bridge
