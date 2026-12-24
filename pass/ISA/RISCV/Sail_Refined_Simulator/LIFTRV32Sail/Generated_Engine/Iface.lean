/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `generated`: `Fast_Engine`'s state as the target of the `ISem` compiler (milestone G3)

The compiler (`pass/ISA/Shared/LIFT/ISemCompile.lean`) turns an `ISem` term into code over an interface
of machine words (`FIface`). This module gives `Fast_Engine`'s state that interface, `fastIface`:
- the context is `Fast_Engine`'s state before the instruction (`Fast_Engine.M`): the pc and `K` (for `misa`, the
  RAM bounds and the HTIF window) are read from it;
- the state the code changes is `CS`: the next pc, the registers (`Fast_Engine`'s `Regs`, read with
  `rget`, the register number masked to 5 bits, a `Reg`) and the pages. A register write is recorded as the
  state's one pending write (`w`, `rd`, `v`), after the one before it, if any, is done (`CS.regs`: the
  registers with the pending write, by `rset`); the end of `generated`'s step does it (`Generated_Engine/Step.lean`), in
  one place for every kind, as `fast`'s shared join point does. Every term keeps its meaning whatever
  its writes and reads (the view reads `CS.regs`). An RV32I or M kind writes at most one register,
  after its reads, so where its function is inlined nothing is pending at a read or at the write, and
  the write is handed to the step's end;
- a load or store of 1, 2 or 4 bytes is `rd8`/`rd16`/`rd32` or `wr8`/`wr16`/`wr32` when it is a plain
  RAM access (`ramOK`: aligned, in RAM, outside the HTIF window); otherwise it declines (`none`), and the
  step goes to `Fast_Engine`'s slow path;
- the only CSR read is `misa` (0x301), from `K`; a term that reads another is not compiled.
The proof that each operation is `archIface`'s on the view (`fastIface_sound`) is in `Generated_Engine/IfaceSound.lean`.
-/
import LIFT.ISemCompile
import LIFTRV.ISem
import LIFTRV32Sail.Fast_Engine.Step

namespace LIFTRV32Sail.Generated_Engine

open LIFT LIFT.ISem LIFTRV LIFTRV32Sail.Fast_Engine

/-- What compiled code changes: the next pc, the registers and the pages. The registers are `x` with
one pending write (`w`: there is one; `rd`, `v`: its register and value), which the step's end does
(`CS.regs`), so that a step makes its register write in one place, as `fast`'s step does. -/
structure CS where
  npc   : UInt32
  x     : Regs
  pages : Pages
  w     : Bool
  rd    : Reg
  v     : UInt32

/-- The registers a state stands for: `x` with its pending write. -/
@[inline] def CS.regs (s : CS) : Regs := bif s.w then rset s.x s.rd s.v else s.x

/-- The compiled code's start from `Fast_Engine`'s state: the next pc is pc + 4, no write pending. -/
@[inline] def start (m : M) : CS := ⟨m.pc + 4, m.x, m.pages, false, 0, 0⟩

/-- A register number: its low 5 bits (a 5-bit field arrives as a `UInt32` whose low bits are it), as a
`Reg` (the mask gives the bound, so the read or write at it has no bound check). -/
@[inline] def regIdx (r : UInt32) : Reg := Reg.ofLow r

/-- What `generated`'s step promises about the decoder's fields, by the field's sort (`isem_gen`'s `forms`):
the 12-, 13- and 21-bit immediates (I, S, B, J) are the decoder's `immI`/`immS`/`immB`/`immJ`, already
sign-extended (`sext`); the 20-bit upper immediate is the decoder's `w &&& 0xFFFFF000`, the field
shifted up by 12 (`shl 12`); any other field (register numbers, the shift amount, FENCE's fields) is
the word's low bits (`low`). -/
def rvForm : Ty → FForm
  | .bv 12 => .sext
  | .bv 13 => .sext
  | .bv 21 => .sext
  | .bv 20 => .shl 12
  | _ => .low

/-- A load of `n` bytes at `a`, when it is a plain RAM access. -/
@[inline] def rdMemF (k : K) (pages : Pages) : (n : Nat) → UInt32 → Option (Word (8 * n))
  | 1 => fun a => if ramOK k a 0 then some ((rd8 pages a).toUInt32 : UInt32) else none
  | 2 => fun a => if ramOK k a 1 then some ((rd16 pages a).toUInt32 : UInt32) else none
  | 4 => fun a => if ramOK k a 3 then some (rd32 pages a : UInt32) else none
  | _ => fun _ => none

/-- A store of `n` bytes at `a`, when it is a plain RAM access. -/
@[inline] def wrMemF (k : K) (pages : Pages) : (n : Nat) → UInt32 → Word (8 * n) → Option Pages
  | 1 => fun a v => if ramOK k a 0 then some (wr8 pages a (v : UInt32).toUInt8) else none
  | 2 => fun a v => if ramOK k a 1 then some (wr16 pages a (v : UInt32)) else none
  | 4 => fun a v => if ramOK k a 3 then some (wr32 pages a (v : UInt32)) else none
  | _ => fun _ _ => none

/-- `Fast_Engine`'s state as the compiler's target. -/
@[inline] def fastIface : FIface isemSig RV32_Arch_Model.ExceptionType M CS where
  pc m _ := (m.pc : UInt32)
  npc _ s := (s.npc : UInt32)
  setPc _ s v := { s with npc := (v : UInt32) }
  rdReg _ s r := (rget s.regs (regIdx r) : UInt32)
  wrReg _ s r v := { s with x := s.regs, w := true, rd := regIdx r, v := (v : UInt32) }
  rdMem m s n a := rdMemF m.k s.pages n (a : UInt32)
  wrMem m s n a v := (wrMemF m.k s.pages n (a : UInt32) v).map fun p => { s with pages := p }
  rdCsr c := if c = 0x301#12 then some fun m _ => (m.k.misa : UInt32) else none

end LIFTRV32Sail.Generated_Engine
