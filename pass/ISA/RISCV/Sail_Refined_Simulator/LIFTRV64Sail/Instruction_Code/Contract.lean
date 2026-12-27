/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the contract of an instruction code

RV32's `Instruction_Code/Contract.lean` at RV64. What every dispatch (`Step_Dispatch`, `Cache_Dispatch`,
`Block_Dispatch`) needs from an instruction code (`Instruction_Code/Code_Knob.lean`), stated once. The dispatches'
theorems assume `Contract code` and nothing else about the code; each code proves it once, and every combination of
a code and a dispatch has the engine contract by instantiation.

- `exec_result`: running the code with any continuations is `ExecResult.elim` of its direct result (`resultOf`).
  So the arms of the step, of the cache and of the block, which differ only in their continuations, run the same
  instruction, by construction.
- `result_miss`, `isUnknown_iff`: `miss` comes from the unknown instruction and from nothing else, and
  `isUnknownOf` tests for it.
- `store_ok`: a store of a decoded instruction (one the code's decoder gives for some word) changes the memory only
  in the 8-byte-aligned word of its physical address `ea`, and keeps the pages well formed (`PagesOK`), so a decode
  cache stays right when it drops that word's two 4-byte slots. It is stated for the decoder's instructions only (a
  cache entry is one): a generated store computes its address from the immediate's 12 bits, as the term does, and
  the arm's `ea` from the immediate as the decoder gives it, sign-extended; the two are the same address for the
  decoder's immediates.
- `step_spec`: the code's step (`stepOf`: `Fast_Engine`'s guards, translation of the pc, fetch, the code's decoder
  and instruction, `Fast_Engine`'s end of a step and slow path) is `RV64_Arch_Model`'s driver step on the view and keeps
  `Fast_Engine`'s invariant (`Fast_Arch_Proof.RSpec`).
-/
import LIFTRV64Sail.Instruction_Code.Code_Knob
import LIFTRV64Sail.Fast_Arch_Proof.Map

namespace LIFTRV64Sail.Instruction_Code

open LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Fast_Arch_Proof LIFTRV32Sail.Fast_Arch_Proof

/-- **The contract of an instruction code** (see the module's header). -/
structure Contract (code : CodeKnob) : Prop where
  exec_result : ∀ {β : Type} (d : DecodedOf code) (pc : UInt64) (x : Regs) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : Reg → UInt64 → β) (jump : UInt64 → β)
    (jumpWrite : UInt64 → Reg → UInt64 → β) (store : Pages → UInt64 → β) (slow miss : Unit → β),
    execOf code d pc x pages k next nextWrite jump jumpWrite store slow miss =
      (resultOf code d pc x pages k).elim next nextWrite jump jumpWrite store slow miss
  result_miss : ∀ (d : DecodedOf code) (pc : UInt64) (x : Regs) (pages : Pages) (k : K),
    resultOf code d pc x pages k = .miss ↔ d = unknownOf code
  isUnknown_iff : ∀ d : DecodedOf code, isUnknownOf code d = true ↔ d = unknownOf code
  store_ok : ∀ (w : UInt32) (pc : UInt64) (x : Regs) (pages : Pages) (k : K) (pages' : Pages) (ea : UInt64),
    resultOf code (decodeOf code w k) pc x pages k = .store pages' ea → PagesOK pages →
    PagesOK pages' ∧ ∀ y, y / 8 ≠ ea.toNat / 8 → byteAt pages' y = byteAt pages y
  step_spec : ∀ m : M, Inv m →
    RSpec m (stepOf code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k)

/-- The step's arms are `elim` of the direct result (`exec_result` at the step's continuations). -/
theorem Contract.stepOf_eq {code : CodeKnob} (hc : Contract code) (pc : UInt64) (x : Regs) (pages : Pages)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) :
    stepOf code pc x pages minstret mcycle mtime mip minc cnt k =
      if noIrq mip k.hot && pc &&& 3 == 0 then
        if ramOK k.hot (xlF k.hot pages pc) 3 then
          (resultOf code (decodeOf code (rd32 pages (xlF k.hot pages pc).toUInt32) k) pc x pages k).elim
            (fun _ => fin (pc + 4) x pages minstret mcycle mtime mip cnt k)
            (fun rd v => fin (pc + 4) (rset x rd v) pages minstret mcycle mtime mip cnt k)
            (fun t => fin t x pages minstret mcycle mtime mip cnt k)
            (fun t rd v => fin t (rset x rd v) pages minstret mcycle mtime mip cnt k)
            (fun pages' _ => fin (pc + 4) x pages' minstret mcycle mtime mip cnt k)
            (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
            (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k := by
  unfold stepOf
  dsimp only
  rw [hc.exec_result]

/-! ## Alignment and bounds from the fast path's guards -/

/-- The alignment `ramOK` checks. -/
theorem align_of_ramOK {h : Hot} {a mask : UInt64} (hr : ramOK h a mask = true) : a &&& mask = 0 :=
  (ramOK_parts h a mask hr).1

/-- An address `ramOK` admits is below 2^32, so its low 32 bits are it. -/
theorem toUInt32_of_ramOK {h : Hot} {a mask : UInt64} (hr : ramOK h a mask = true) :
    a.toUInt32.toNat = a.toNat := by
  rw [UInt64.toNat_toUInt32]; exact Nat.mod_eq_of_lt (ramOK_parts h a mask hr).2.2.1

/-- An address `ramOK` admits is its low 32 bits, back at 64 bits. -/
theorem toUInt64_toUInt32_of_ramOK {h : Hot} {a mask : UInt64} (hr : ramOK h a mask = true) :
    a.toUInt32.toUInt64 = a := by
  apply UInt64.toNat_inj.mp
  rw [UInt32.toNat_toUInt64, toUInt32_of_ramOK hr]

/-- A fetch's physical address that `ramOK` admits is 4-aligned, as a cache key. -/
theorem key_mod4_of_ramOK {h : Hot} {a : UInt64} (hr : ramOK h a 3 = true) : a.toUInt32.toNat % 4 = 0 := by
  rw [toUInt32_of_ramOK hr]; exact and3_mod4_64 a (align_of_ramOK hr)

end LIFTRV64Sail.Instruction_Code
