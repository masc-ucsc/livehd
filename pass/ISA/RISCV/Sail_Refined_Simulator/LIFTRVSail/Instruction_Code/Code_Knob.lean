/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the instruction code knob, and what each code gives a dispatch

The engines of route 1 are composed of two knobs (`Engine_Knobs.lean`): the **instruction code**, which
runs one decoded instruction, and the **dispatch**, which finds the instruction and runs the steps
(`Step_Dispatch`: fetch and decode every step; `Cache_Dispatch`: a decode cache; `Block_Dispatch`: basic
blocks over the cache). The codes are `CodeKnob.hand` (`Fast_Engine`'s hand-written arms,
`Instruction_Code/Hand_Arms.lean`) and `CodeKnob.generated` (G3's functions generated from the `ISem` terms,
`Instruction_Code/Generated_Arms.lean`).

What a dispatch takes from a code, each a `match` on the knob (not a type class: a dispatch is
compiled once with every code's arms inlined, then specialized on a literal knob with
`@[specialize code]`, which deletes the other code's arms; through a class the continuations would
escape the generic code and be allocated as closures at every step):
- `DecodedOf code`: its decoded instruction (both: `Fast_Engine.DI`), with `unknownOf code` the one it does
  not know (no cache entry, or a word the decoder does not decode), and `isUnknownOf` its test;
- `decodeOf code w k`: the decoder (both: `Fast_Engine.fastDecode` with `misa.M` from `k`);
- `execOf code d pc x pages k next nextWrite jump jumpWrite store slow miss`: the instruction at `pc`,
  in continuation style, one continuation per way it can end (`ExecResult`);
- `resultOf`: the same, as an `ExecResult`;
- `stepOf code`: the code's own step on the state's fields: `Fast_Engine`'s guards, fetch and decode,
  `execOf` with `Fast_Engine`'s end of a step (`fin`), else `Fast_Engine`'s slow path. For `hand` it is
  `Fast_Engine.stepF` (`rfl`), for `generated` it is `Generated_Engine.genStepF`.

What a code must prove about these, once, is its contract (`Instruction_Code/Contract.lean`).
-/
import LIFTRVSail.Instruction_Code.Exec_Result
import LIFTRVSail.Instruction_Code.Hand_Arms
import LIFTRVSail.Instruction_Code.Generated_Arms

namespace LIFTRVSail.Instruction_Code

open LIFTRVSail.Fast_Engine

/-- The instruction code of an engine: `Fast_Engine`'s hand-written arms (`hand`, the knob word `fast`), or
G3's functions generated from the `ISem` terms (`generated`). -/
inductive CodeKnob where
  | hand
  | generated
  deriving DecidableEq, Repr, Inhabited

/-- A code's decoded instruction. -/
abbrev DecodedOf : CodeKnob → Type
  | .hand => DI
  | .generated => DI

/-- The decoded instruction a code does not know: no cache entry, or a word its decoder does not
decode. -/
@[inline] def unknownOf : (code : CodeKnob) → DecodedOf code
  | .hand => DI.slow
  | .generated => DI.slow

/-- Whether a decoded instruction is `unknownOf code`. -/
@[inline] def isUnknownOf : (code : CodeKnob) → DecodedOf code → Bool
  | .hand, d => match (d : DI) with | .slow => true | _ => false
  | .generated, d => match (d : DI) with | .slow => true | _ => false

/-- A code's decoder: the word, with `misa.M` from `k`. -/
@[inline] def decodeOf : (code : CodeKnob) → UInt32 → K → DecodedOf code
  | .hand, w, k => fastDecode w (k.misa &&& 0x1000 != 0)
  | .generated, w, k => fastDecode w (k.misa &&& 0x1000 != 0)

/-- A code's instruction at `pc`, in continuation style (`ExecResult` names the continuations). -/
@[inline] def execOf {β : Type} : (code : CodeKnob) → DecodedOf code → UInt32 → Array UInt32 → Pages → K →
    (Unit → β) → (UInt32 → UInt32 → β) → (UInt32 → β) → (UInt32 → UInt32 → UInt32 → β) →
    (Pages → UInt32 → β) → (Unit → β) → (Unit → β) → β
  | .hand => handExec
  | .generated => generatedExec

/-- A code's instruction at `pc`, in direct form. -/
def resultOf (code : CodeKnob) (d : DecodedOf code) (pc : UInt32) (x : Array UInt32) (pages : Pages)
    (k : K) : ExecResult :=
  execOf code d pc x pages k (fun _ => .next) .nextWrite .jump .jumpWrite .store (fun _ => .slow)
    (fun _ => .miss)

/-- **A code's step on the state's fields**: `Fast_Engine`'s guards (no interrupt can be taken, the fetch
reads RAM), its fetch and the code's decoder, then the code's instruction with `Fast_Engine`'s end of a
step (`fin`: Sail's `minstret` update and the clock) as every retiring continuation; the slow path for
`slow`, `miss` and a failed guard. -/
@[inline] def stepOf (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
  if noIrq mip k && ramOK k pc 3 then
    execOf code (decodeOf code (rd32 pages pc) k) pc x pages k
      (fun _ => fin (pc + 4) x pages minstret mcycle mtime mip cnt k)
      (fun rd v => fin (pc + 4) (rset x rd v) pages minstret mcycle mtime mip cnt k)
      (fun t => fin t x pages minstret mcycle mtime mip cnt k)
      (fun t rd v => fin t (rset x rd v) pages minstret mcycle mtime mip cnt k)
      (fun pages' _ => fin (pc + 4) x pages' minstret mcycle mtime mip cnt k)
      (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
      (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
  else slowF pc x pages minstret mcycle mtime mip minc cnt k

end LIFTRVSail.Instruction_Code
