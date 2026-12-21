/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: what one instruction did, in direct form (`ExecResult`)

RV32's `Instruction_Code/Exec_Result.lean` at RV64. An instruction code (`Instruction_Code/Code_Knob.lean`) runs a
decoded instruction in continuation style: the dispatch that calls it (`Step_Dispatch`, `Cache_Dispatch`,
`Block_Dispatch`) passes one continuation per way the instruction can end, and the instruction ends in exactly one
of them. `ExecResult` is the same choice as data, for the proofs: the contract (`Instruction_Code/Contract.lean`)
says that running the code with any continuations is `ExecResult.elim` of its direct result (`resultOf`), so the
step's, the cache's and the block's arms agree by construction.

- `next`: retired; the next pc is pc + 4; the registers and the memory are unchanged.
- `nextWrite rd v`: retired; the next pc is pc + 4; register `rd` gets `v`.
- `jump t`: retired; the next pc is `t` (a taken branch, a jump); nothing else changed.
- `jumpWrite t rd v`: retired; the next pc is `t`; register `rd` gets `v` (JAL, JALR).
- `store pages ea`: retired; the next pc is pc + 4; the memory is now `pages`, after a store at the PHYSICAL
  address `ea` (the store's translation for a write), whose bytes lie in the 8-byte-aligned word of `ea`.
- `slow`: not run on the fast path (its own guard failed: a trap, a device, a translation that is not a hit, a
  misaligned access or jump); the dispatch runs `Fast_Engine`'s slow path.
- `miss`: the decoded instruction is the code's unknown one (`unknownOf`): no cache entry, or a word the decoder
  does not know.
-/
import LIFTRV64Sail.Fast_Engine.State

namespace LIFTRV64Sail.Instruction_Code

open LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine

/-- What one instruction did on the fast path (see the module's header). -/
inductive ExecResult where
  | next
  | nextWrite (rd : Reg) (v : UInt64)
  | jump (t : UInt64)
  | jumpWrite (t : UInt64) (rd : Reg) (v : UInt64)
  | store (pages : Pages) (ea : UInt64)
  | slow
  | miss

/-- The continuation an `ExecResult` chooses, applied to its fields. -/
@[inline] def ExecResult.elim {β : Type} (r : ExecResult) (next : Unit → β) (nextWrite : Reg → UInt64 → β)
    (jump : UInt64 → β) (jumpWrite : UInt64 → Reg → UInt64 → β) (store : Pages → UInt64 → β)
    (slow : Unit → β) (miss : Unit → β) : β :=
  match r with
  | .next => next ()
  | .nextWrite rd v => nextWrite rd v
  | .jump t => jump t
  | .jumpWrite t rd v => jumpWrite t rd v
  | .store pages ea => store pages ea
  | .slow => slow ()
  | .miss => miss ()

end LIFTRV64Sail.Instruction_Code
