/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the engine `arch`: the page table of the bytes written

`RV32_Arch_Model`'s memory is a function (`LIFT.Mem`): each byte a store writes wraps the old function in one more
`if` (`LIFT.Mem.write`), so a read walks back through every earlier store and a long run takes time quadratic in
its length. The engine `arch` (`Engine.lean`) keeps the bytes written so far in a page table instead: 4 KiB pages
in a hash map, keyed by the page number (`Pages`). The machine it steps reads the table first and the program
image below it (`overlay`). After each step, the bytes the step can write, those of its store (the second part of
`driverStepFP`, `Arch_Engine/Step.lean`: from the instruction the step decoded), go into the table as the step left
them (`fold`), so the machine of the next step again reads through no more than one step's writes.

- `pageByte pg j`: byte `j` of the page `pg`, 0 past its end;
- `overlay t base`: the memory that reads a byte from the table's page where the table has one, else from `base`;
- `pageOf t base p`: page `p` as `overlay t base` reads it, as a page of 4096 bytes: the table's page when it holds
  4096 bytes, else a new page read byte by byte (from a table's page of another size, or from `base`);
- `setByte`, `setBytes`: bytes into the table, each into its page as `pageOf` gives it;
- `fold t base fp a'`: after a step to the machine `a'`, the bytes `fp` the step can write, as `a'` holds them, into
  the table.

The proofs (`Arch_Engine/Fold.lean`, kernel-only): after `setBytes` the table's memory is the written bytes, and the
old memory elsewhere, for every table and every base (a page of the wrong size is read again, so no invariant is
needed); with the frame of a step (`driverStepFP_frame`: it changes memory only at its bytes), the folded memory is
the step's memory at every address (`fold_mem`).
-/
import LIFTRV32Sail.Arch_Engine.Step
import Std.Data.HashMap

namespace LIFTRV32Sail.Arch_Engine

/-- The pages written so far: page `p` holds the bytes `p * 4096 .. p * 4096 + 4095`. -/
abbrev Pages := Std.HashMap Nat ByteArray

/-- Byte `j` of the page `pg`, 0 past its end. -/
@[inline] def pageByte (pg : ByteArray) (j : Nat) : UInt8 :=
  if h : j < pg.size then pg[j] else 0

/-- The memory of the table `t` over `base`: a byte of the table's page where the table has one, else `base`'s. -/
def overlay (t : Pages) (base : LIFT.Mem) : LIFT.Mem :=
  fun a => match t[a / 4096]? with
    | some pg => (pageByte pg (a % 4096)).toBitVec
    | none => base a

/-- A page of 4096 bytes, byte `j` from `f j`. -/
def mkPage (f : Nat → UInt8) : ByteArray :=
  ⟨Array.ofFn (n := 4096) fun j => f j.val⟩

/-- Page `p` as `overlay t base` reads it, as 4096 bytes: the table's page when it holds 4096 bytes, else a new
page read byte by byte from the table's page (of another size) or from `base`. -/
def pageOf (t : Pages) (base : LIFT.Mem) (p : Nat) : ByteArray :=
  match t[p]? with
  | some pg => if pg.size = 4096 then pg else mkPage fun j => pageByte pg j
  | none => mkPage fun j => UInt8.ofBitVec (base (p * 4096 + j))

/-- Byte `j` of the page `pg` set to `b`, when `j` is inside the page. -/
@[inline] def pageSet (pg : ByteArray) (j : Nat) (b : UInt8) : ByteArray :=
  if h : j < pg.size then pg.set j b h else pg

/-- The byte `b` at address `a` into the table. -/
def setByte (t : Pages) (base : LIFT.Mem) (a : Nat) (b : UInt8) : Pages :=
  t.insert (a / 4096) (pageSet (pageOf t base (a / 4096)) (a % 4096) b)

/-- The bytes `ws` (address, byte) into the table, in order. -/
def setBytes (t : Pages) (base : LIFT.Mem) : List (Nat × UInt8) → Pages
  | [] => t
  | (a, b) :: ws => setBytes (setByte t base a b) base ws

/-- **The fold of a step**: after a step to the machine `a'`, the bytes `fp` it can write (`driverStepFP`'s, the bytes
of the step's store; none when the step ran no store), as `a'` holds them, into the table. -/
def fold (t : Pages) (base : LIFT.Mem) (fp : List Nat) (a' : RV32_Arch_Model.Machine) : Pages :=
  setBytes t base (fp.map fun y => (y, UInt8.ofBitVec (a'.mem y)))

end LIFTRV32Sail.Arch_Engine
