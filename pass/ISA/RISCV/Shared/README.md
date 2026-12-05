# LIFT's RISC-V shared modules (prefix `LIFTRV`)

What both RISC-V routes use. Nothing here depends on one route.

## What is here

| module | what |
|---|---|
| `LIFTRV/Arch.lean` | the RV32 architectural state, without memory |
| `LIFTRV/ISem.lean` | RV32's widths for `ISem` (`isemSig`: 32-bit registers, pc and addresses, 5-bit register numbers, 12-bit CSR numbers), used by both routes |
| `LIFTRV/Audit.lean` | the axiom gate lines of this prefix's theorems |

`LIFTRV.State` has four parts:
- `pc`: the program counter, `BitVec 32`;
- `x`: the 32 integer registers, `Fin 32 → BitVec 32`;
- `csr`: the machine-mode CSRs (`misa`, `mie`, `mip`, `mtvec`, `mscratch`, `mepc`, `mcause`,
  `mtval`, `mcountinhibit`, `tselect`; the 64-bit `mstatus`, whose high half is `mstatush`, as in
  Sail's RV32 model; the 64-bit `mcycle`, `minstret`, `mtime`, `mtimecmp`);
- `priv`: the privilege mode (`user`, `supervisor`, `machine`).

Register `x0` reads 0 and ignores writes:
- `State.readX` and `State.writeX` implement that;
- `State.readX_zero`: `x0` reads 0 in every state;
- `State.readX_writeX`: a read after a write gives the written value at the written register,
  unless it is `x0`, and the old value elsewhere.

Every route's proofs about registers start from these two lemmas.

## Why a plain `BitVec` record

- It is the state that proofs talk about. It has no arrays, machine words or monads.
- A route's fast state (an `Array UInt32`, loop arguments) is related to it by a `view` function.
- Sail's state (hash maps) is related to it by a `toSail` function.
- Memory is separate: `LIFT.Mem` in `../../Shared` for proofs, `ByteArray` pages for speed.

## Next

- The decode fields of an instruction word (opcode, rd, rs1, rs2, funct3, funct7, immediates), with
  their lemmas.
- The commit record both routes emit: pc, instruction word, register write, memory access, trap.
- Both come with milestone M2.
