/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V: the RV32 architectural state

LIFT (Lean ISA simulator, Fast and Trusted) is LiveHD's fast, proved RISC-V ISA simulator
(`pass/ISA/README.md`). This module is the RV32 architectural state every RISC-V route shares: the
program counter, the 32 integer registers, the machine-mode CSRs and the privilege mode. Memory and
devices are separate.

Register `x0` reads as 0 and ignores writes: `readX` and `writeX` say so, and the two lemmas below
are what every route's proofs use about it. The state is a plain `BitVec` record, written for
proofs; a route's fast form (machine words, arrays) is related to it by a `view` function.
-/

namespace LIFTRV

/-- The machine-mode CSRs LIFT models (RV32, M-mode). Counters and the timer are 64 bits wide.
`mstatus` is 64 bits as in Sail's RV32 model: the architectural `mstatus` is its low half and
`mstatush` its high half. `tselect` is the trigger-select CSR (no triggers exist; Sail reads it back
complemented). -/
structure Csr where
  mstatus       : BitVec 64 := 0
  misa          : BitVec 32 := 0
  mie           : BitVec 32 := 0
  mip           : BitVec 32 := 0
  mtvec         : BitVec 32 := 0
  mscratch      : BitVec 32 := 0
  mepc          : BitVec 32 := 0
  mcause        : BitVec 32 := 0
  mtval         : BitVec 32 := 0
  mcountinhibit : BitVec 32 := 0
  mcycle        : BitVec 64 := 0
  minstret      : BitVec 64 := 0
  mtime         : BitVec 64 := 0
  mtimecmp      : BitVec 64 := 0
  tselect       : BitVec 32 := 0
deriving Repr, DecidableEq

/-- The privilege modes of RISC-V. -/
inductive Priv where
  | user
  | supervisor
  | machine
deriving Repr, DecidableEq

/-- The architectural state of an RV32 hart, without memory. -/
structure State where
  pc   : BitVec 32
  /-- the stored registers; entry 0 is never read (`readX`) -/
  x    : Fin 32 → BitVec 32
  csr  : Csr
  priv : Priv

/-- Register `i`; `x0` always reads 0. -/
def State.readX (s : State) (i : Fin 32) : BitVec 32 :=
  if i = 0 then 0 else s.x i

/-- Write register `i`; a write to `x0` changes nothing. -/
def State.writeX (s : State) (i : Fin 32) (v : BitVec 32) : State :=
  if i = 0 then s else { s with x := fun j => if j = i then v else s.x j }

/-- `x0` reads 0 in every state. -/
theorem State.readX_zero (s : State) : s.readX 0 = 0 := by
  simp [State.readX]

/-- Reading after a write: the written value at the written register unless it is `x0`, else the
old value. -/
theorem State.readX_writeX (s : State) (i j : Fin 32) (v : BitVec 32) :
    (s.writeX i v).readX j = if j = i ∧ i ≠ 0 then v else s.readX j := by
  unfold State.writeX State.readX
  by_cases hi : i = 0
  · subst hi; by_cases hj : j = 0 <;> simp [hj]
  · by_cases hj : j = 0
    · subst hj; simp [hi, Ne.symm hi]
    · by_cases hji : j = i <;> simp [hi, hj, hji]

end LIFTRV
