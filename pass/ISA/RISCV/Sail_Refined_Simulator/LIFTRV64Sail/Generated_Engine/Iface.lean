/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `generated`: `Fast_Engine`'s state as the target of the `ISem` compiler

RV32's `Generated_Engine/Iface.lean` at RV64. The compiler (`pass/ISA/Shared/LIFT/ISemCompile.lean`) turns an `ISem`
term into code over an interface of machine words (`FIface`). This module gives the RV64 `Fast_Engine`'s state that
interface, `fastIface`:
- the context is `Fast_Engine`'s state before the instruction (`Fast_Engine.M`): the pc and `K` (for `misa`, the
  translation flags, the software TLB, the HTIF window) are read from it;
- the state the code changes is `CS`: the next pc, the registers (`Fast_Engine`'s `Regs`, read with `rget`, the
  register number masked to 5 bits, a `Reg`) and the pages. A register write is recorded as the state's one pending
  write (`w`, `rd`, `v`), after the one before it, if any, is done (`CS.regs`: the registers with the pending
  write, by `rset`); the end of `generated`'s step does it (`Generated_Engine/Step.lean`), in one place for every
  kind, as `fast`'s shared join point does. An RV64I or M kind writes at most one register, after its reads, so
  where its function is inlined nothing is pending at a read or at the write, and the write is handed to the step's
  end;
- a load of 1, 2, 4 or 8 bytes at a virtual address is `rd8`/`rd16`/`rd32`/`rd64` at its translation for a read
  (`xlR`: Bare, or a hit of the software TLB for read), a store `wr8`/`wr16`/`wr32`/`wr64` at its translation for a
  write (`xlW`), when that is a plain RAM access (`ramOK`: aligned, in RAM, outside the HTIF window); otherwise it
  declines (`none`), and the step goes to `Fast_Engine`'s slow path. A hit of the software TLB is a hit of Sail's
  TLB, so the translation leaves the machine unchanged (no TLB fill);
- the only CSR read is `misa` (0x301), from `K.a`; a term that reads another is not compiled;
- the only CSR write is the TLB fill of a read's translation (`xlatRCsr`, 0x8C2: the loads write the address
  there before they read it): it changes nothing when data accesses are not translated or the software TLB has a
  hit for a read, and declines otherwise (a page walk, which may fill Sail's TLB, runs on the slow path). No other CSR write is compiled: the AMOs, LR/SC and the CSR and system instructions run on
  the slow path.
The proof that each operation is `archIface`'s on the view is to come (`Generated_Engine/IfaceSound.lean`, as
RV32's).
-/
import LIFT.ISemCompile
import LIFTRV64Sail.ISemIface
import LIFTRV64Sail.Fast_Engine.Step

namespace LIFTRV64Sail.Generated_Engine

open LIFT LIFT.ISem LIFTRV64Sail.ISem LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine

/-- What compiled code changes: the next pc, the registers and the pages. The registers are `x` with one pending
write (`w`: there is one; `rd`, `v`: its register and value), which the step's end does (`CS.regs`), so that a step
makes its register write in one place, as `fast`'s step does. -/
structure CS where
  npc   : UInt64
  x     : Regs
  pages : Pages
  w     : Bool
  rd    : Reg
  v     : UInt64

/-- The registers a state stands for: `x` with its pending write. -/
@[inline] def CS.regs (s : CS) : Regs := bif s.w then rset s.x s.rd s.v else s.x

/-- The compiled code's start from `Fast_Engine`'s state: the next pc is pc + 4, no write pending. -/
@[inline] def start (m : M) : CS := ⟨m.pc + 4, m.x, m.pages, false, 0, 0⟩

/-- A register number: its low 5 bits (a 5-bit field arrives as a `UInt32` whose low bits are it), as a `Reg` (the
mask gives the bound, so the read or write at it has no bound check). -/
@[inline] def regIdx (r : UInt32) : Reg := Reg.ofLow r

/-- What `generated`'s step promises about the decoder's fields, by the field's sort (`isem_gen`'s `forms`): the
12-, 13- and 21-bit immediates (I, S, B, J) are the decoder's `immI`/`immS`/`immB`/`immJ`, already sign-extended to
32 bits (`sext`); the 20-bit upper immediate is the decoder's `w &&& 0xFFFFF000`, the field shifted up by 12
(`shl 12`); any other field (register numbers, the 6- and 5-bit shift amounts, FENCE's fields) is the word's low
bits (`low`). RV32's forms: the RV64 decoder gives the fields as RV32's does. -/
def rvForm : Ty → FForm
  | .bv 12 => .sext
  | .bv 13 => .sext
  | .bv 21 => .sext
  | .bv 20 => .shl 12
  | _ => .low

/-- A load of `n` bytes at the virtual address `a`, when its translation for a read is a plain RAM access. -/
@[inline] def rdMemF (h : Hot) (pages : Pages) : (n : Nat) → UInt64 → Option (Word (8 * n))
  | 1 => fun a => let pa := xlR h pages a
    if ramOK h pa 0 then some ((rd8 pages pa.toUInt32).toUInt32 : UInt32) else none
  | 2 => fun a => let pa := xlR h pages a
    if ramOK h pa 1 then some ((rd16 pages pa.toUInt32).toUInt32 : UInt32) else none
  | 4 => fun a => let pa := xlR h pages a
    if ramOK h pa 3 then some (rd32 pages pa.toUInt32 : UInt32) else none
  | 8 => fun a => let pa := xlR h pages a
    if ramOK h pa 7 then some (rd64 pages pa.toUInt32 : UInt64) else none
  | _ => fun _ => none

/-- A store of `n` bytes at the virtual address `a`, when its translation for a write is a plain RAM access. -/
@[inline] def wrMemF (h : Hot) (pages : Pages) : (n : Nat) → UInt64 → Word (8 * n) → Option Pages
  | 1 => fun a v => let pa := xlW h pages a
    if ramOK h pa 0 then some (wr8 pages pa.toUInt32 (v : UInt32).toUInt8) else none
  | 2 => fun a v => let pa := xlW h pages a
    if ramOK h pa 1 then some (wr16 pages pa.toUInt32 (v : UInt32)) else none
  | 4 => fun a v => let pa := xlW h pages a
    if ramOK h pa 3 then some (wr32 pages pa.toUInt32 (v : UInt32)) else none
  | 8 => fun a v => let pa := xlW h pages a
    if ramOK h pa 7 then some (wr64 pages pa.toUInt32 (v : UInt64)) else none
  | _ => fun _ _ => none

/-- The TLB fill of a read's translation at the virtual address `a` (`xlatRCsr`): no change when data accesses are
not translated or the software TLB has a hit for a read; else (a page walk, which may fill Sail's TLB) it declines.
The read that follows makes its own test (`rdMemF`: a plain RAM access at the translation), which fails wherever this
one does, so the compiled engine runs each load without this test (`Generated_Engine/Funs.lean`, `@[csimp]`): with it,
a branch before the read, the compiled code built its state as a heap record at every load when translation was on. -/
@[inline] def wrCsrF (h : Hot) (s : CS) (a : UInt64) : Option CS :=
  if h.bareD || look h.tags h.pas h.sp s.pages 2 a != 0 then some s else none

/-- `Fast_Engine`'s state as the compiler's target. -/
@[inline] def fastIface : FIface isemSig64 RV64_Arch_Model.ExceptionType M CS where
  pc m _ := (m.pc : UInt64)
  npc _ s := (s.npc : UInt64)
  setPc _ s v := { s with npc := (v : UInt64) }
  rdReg _ s r := (rget s.regs (regIdx r) : UInt64)
  wrReg _ s r v := { s with x := s.regs, w := true, rd := regIdx r, v := (v : UInt64) }
  rdMem m s n a := rdMemF m.k.hot s.pages n (a : UInt64)
  wrMem m s n a v := (wrMemF m.k.hot s.pages n (a : UInt64) v).map fun p => { s with pages := p }
  rdCsr c := if c = 0x301#12 then some fun m _ => (UInt64.ofBitVec m.k.a.csr.misa : UInt64) else none
  wrCsr c := if c = xlatRCsr then some fun m s a => wrCsrF m.k.hot s (a : UInt64) else none

end LIFTRV64Sail.Generated_Engine
