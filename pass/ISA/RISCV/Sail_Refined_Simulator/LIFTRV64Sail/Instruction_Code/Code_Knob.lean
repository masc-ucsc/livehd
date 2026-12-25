/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the instruction code knob, and what each code gives a dispatch

RV32's `Instruction_Code/Code_Knob.lean` at RV64. The engines are composed of two knobs (`Engine_Knobs.lean`): the
**instruction code**, which runs one decoded instruction, and the **dispatch**, which finds the instruction and runs
the steps (`Step_Dispatch`: fetch and decode every step; `Cache_Dispatch`: a decode cache keyed by the physical pc;
`Block_Dispatch`: basic blocks over the cache). The codes are `CodeKnob.hand` (`Fast_Engine`'s hand-written arms,
`Instruction_Code/Hand_Arms.lean`) and `CodeKnob.generated` (the functions generated from the `ISem` terms,
`Instruction_Code/Generated_Arms.lean`).

What a dispatch takes from a code, each a `match` on the knob (not a type class: a dispatch is compiled once with
every code's arms inlined, then specialized on a literal knob with `@[specialize code]`, which deletes the other
code's arms; through a class the continuations would escape the generic code and be allocated as closures at every
step):
- `DecodedOf code`: its decoded instruction (both: `Fast_Engine.DI`), with `unknownOf code` the one it does not know
  (no cache entry, or a word the decoder does not decode), and `isUnknownOf` its test;
- `decodeOf code w k`: the decoder (both: `Fast_Engine.fastDecode` with M when misa.M is on, from `k`);
- `execOf code d pc x pages k next nextWrite jump jumpWrite store slow miss`: the instruction at the virtual `pc`,
  in continuation style, one continuation per way it can end (`ExecResult`); a store's continuation gets its
  physical address;
- `resultOf`: the same, as an `ExecResult`;
- `stepOf code`: the code's own step on the state's fields: `Fast_Engine`'s guards (no interrupt can be taken, the
  pc 4-aligned, its translation for a fetch a plain RAM address), its fetch at the physical pc and the code's
  decoder, `execOf` with `Fast_Engine`'s end of a step (`fin`), else `Fast_Engine`'s slow path. For `hand` it is
  `Fast_Engine.stepF` (`rfl`), for `generated` it is `Generated_Engine.genStepF`.

What a code must prove about these, once, is its contract (`Instruction_Code/Contract.lean`).
-/
import LIFTRV64Sail.Instruction_Code.Exec_Result
import LIFTRV64Sail.Instruction_Code.Hand_Arms
import LIFTRV64Sail.Instruction_Code.Generated_Arms

namespace LIFTRV64Sail.Instruction_Code

open LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine

/-- The instruction code of an engine: `Fast_Engine`'s hand-written arms (`hand`, the knob word `fast`), or the
functions generated from the `ISem` terms (`generated`). -/
inductive CodeKnob where
  | hand
  | generated
  deriving DecidableEq, Repr, Inhabited

/-- A code's decoded instruction. -/
abbrev DecodedOf : CodeKnob → Type
  | .hand => DI
  | .generated => DI

/-- The decoded instruction a code does not know: no cache entry, or a word its decoder does not decode. -/
@[inline] def unknownOf : (code : CodeKnob) → DecodedOf code
  | .hand => DI.slow
  | .generated => DI.slow

/-- Whether a decoded instruction is `unknownOf code`. -/
@[inline] def isUnknownOf : (code : CodeKnob) → DecodedOf code → Bool
  | .hand, d => match (d : DI) with | .slow => true | _ => false
  | .generated, d => match (d : DI) with | .slow => true | _ => false

/-- A code's decoder: the word, with M when misa.M is on (from `k`). -/
@[inline] def decodeOf : (code : CodeKnob) → UInt32 → K → DecodedOf code
  | .hand, w, k => fastDecode w k.hot.misaM
  | .generated, w, k => fastDecode w k.hot.misaM

/-- A code's instruction at the virtual `pc`, in continuation style (`ExecResult` names the continuations). -/
@[inline] def execOf {β : Type} : (code : CodeKnob) → DecodedOf code → UInt64 → Regs → Pages → K →
    (Unit → β) → (Reg → UInt64 → β) → (UInt64 → β) → (UInt64 → Reg → UInt64 → β) →
    (Pages → UInt64 → β) → (Unit → β) → (Unit → β) → β
  | .hand => handExec
  | .generated => generatedExec

/-- A code's instruction at `pc`, in direct form. -/
def resultOf (code : CodeKnob) (d : DecodedOf code) (pc : UInt64) (x : Regs) (pages : Pages) (k : K) :
    ExecResult :=
  execOf code d pc x pages k (fun _ => .next) .nextWrite .jump .jumpWrite .store (fun _ => .slow)
    (fun _ => .miss)

/-- **A code's step on the state's fields**: `Fast_Engine`'s guards (no interrupt can be taken, the pc 4-aligned,
its translation for a fetch `ppc` a plain RAM address), its fetch at `ppc` and the code's decoder, then the code's
instruction with `Fast_Engine`'s end of a step (`fin`: Sail's `minstret` update and the clock) as every retiring
continuation; the slow path for `slow`, `miss` and a failed guard. -/
@[inline] def stepOf (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : R :=
  let h := k.hot
  if noIrq mip h && pc &&& 3 == 0 then
    let ppc := xlF h pages pc
    if ramOK h ppc 3 then
      execOf code (decodeOf code (rd32 pages ppc.toUInt32) k) pc x pages k
        (fun _ => fin (pc + 4) x pages minstret mcycle mtime mip cnt k)
        (fun rd v => fin (pc + 4) (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun t => fin t x pages minstret mcycle mtime mip cnt k)
        (fun t rd v => fin t (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun pages' _ => fin (pc + 4) x pages' minstret mcycle mtime mip cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
    else slowF pc x pages minstret mcycle mtime mip minc cnt k
  else slowF pc x pages minstret mcycle mtime mip minc cnt k

end LIFTRV64Sail.Instruction_Code
