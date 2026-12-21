/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: what one instruction did, in direct form (`ExecResult`)

An instruction code (`Instruction_Code/Code_Knob.lean`) runs a decoded instruction in continuation style:
the dispatch that calls it (`Step_Dispatch`, `Cache_Dispatch`, `Block_Dispatch`) passes one continuation per
way the instruction can end, and the instruction ends in exactly one of them. `ExecResult` is the same
choice as data, for the proofs: the contract (`Instruction_Code/Contract.lean`) says that running the
code with any continuations is `ExecResult.elim` of its direct result (`resultOf`), so the step's, the
cache's and the block's arms agree by construction.

- `next`: retired; the next pc is pc + 4; the registers and the memory are unchanged.
- `nextWrite rd v`: retired; the next pc is pc + 4; register `rd` gets `v`.
- `jump t`: retired; the next pc is `t` (a taken branch, a jump); nothing else changed.
- `jumpWrite t rd v`: retired; the next pc is `t`; register `rd` gets `v` (JAL, JALR).
- `store pages ea`: retired; the next pc is pc + 4; the memory is now `pages`, after a store whose
  bytes lie in the word of `ea`.
- `slow`: not run on the fast path (its own guard failed: a trap, a device, a misaligned access or
  jump); the dispatch runs `Fast_Engine`'s slow path.
- `miss`: the decoded instruction is the code's unknown one (`unknownOf`): no cache entry, or a
  word the decoder does not know.
-/
import LIFTRV32Sail.Fast_Engine.State

namespace LIFTRV32Sail.Instruction_Code

open LIFTRV32Sail.Fast_Engine

/-- What one instruction did on the fast path (see the module's header). -/
inductive ExecResult where
  | next
  | nextWrite (rd : Reg) (v : UInt32)
  | jump (t : UInt32)
  | jumpWrite (t : UInt32) (rd : Reg) (v : UInt32)
  | store (pages : Pages) (ea : UInt32)
  | slow
  | miss

/-- The continuation an `ExecResult` chooses, applied to its fields. -/
@[inline] def ExecResult.elim {β : Type} (r : ExecResult) (next : Unit → β) (nextWrite : Reg → UInt32 → β)
    (jump : UInt32 → β) (jumpWrite : UInt32 → Reg → UInt32 → β) (store : Pages → UInt32 → β)
    (slow : Unit → β) (miss : Unit → β) : β :=
  match r with
  | .next => next ()
  | .nextWrite rd v => nextWrite rd v
  | .jump t => jump t
  | .jumpWrite t rd v => jumpWrite t rd v
  | .store pages ea => store pages ea
  | .slow => slow ()
  | .miss => miss ()

end LIFTRV32Sail.Instruction_Code
