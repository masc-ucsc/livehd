/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: byte-addressed memory, for every ISA

LIFT (Lean ISA simulator, Fast and Trusted, `pass/ISA/README.md`) keeps what does not depend on an
ISA in `pass/ISA/Shared`. This module is the proof-side memory every ISA's reference model uses: a
function from byte address to byte, written one byte at a time. A fast simulator keeps memory in
`ByteArray` pages and is related to this form by a view function. The two lemmas below are the
read-after-write facts every memory proof starts from.
-/

namespace LIFT

/-- Byte-addressed memory: the byte at each address. -/
def Mem := Nat → BitVec 8

/-- Write byte `b` at address `a`. -/
def Mem.write (m : Mem) (a : Nat) (b : BitVec 8) : Mem :=
  fun x => if x = a then b else m x

/-- Reading the written address gives the written byte. -/
theorem Mem.write_same (m : Mem) (a : Nat) (b : BitVec 8) : m.write a b a = b := by
  simp [Mem.write]

/-- Reading any other address gives the old byte. -/
theorem Mem.write_other (m : Mem) (a x : Nat) (b : BitVec 8) (h : x ≠ a) : m.write a b x = m x := by
  simp [Mem.write, h]

end LIFT
