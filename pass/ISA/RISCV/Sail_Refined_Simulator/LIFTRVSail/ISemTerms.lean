/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: the `ISem` term of each RV32I, M, CSR and system instruction, read off `Arch_Model`

The table below lists 62 instruction kinds: the base integer ones of the proofs to Sail
(`Sail_Bridge/Exec.lean`, `classI`: LUI, AUIPC, JAL, JALR, the six branches, the five loads, the three
stores, the immediate and register operations with the shifts, FENCE), the eight of M, and since
milestone M4 the 16 CSR and system ones (CSRRW, CSRRS, CSRRC and their immediate forms, ECALL, EBREAK,
MRET, SRET, WFI, FENCE.I, FENCE.TSO, FENCE.I and FENCE with reserved fields, ILLEGAL). Each row gives a
kind's fields and the `Arch_Model` instruction they make. It is not a term: the command
`isem_table` (`pass/ISA/Shared/LIFT/ISemReify.lean`) reads `Arch_Model.execute`'s definition of each
row and adds:
- `sem_<NAME>`, the kind's `ISem` term, over its fields;
- `sem_<NAME>.eq`: `Arch_Model.execute m (instr) = archRun sem_<NAME> env m`, for every value of the
  fields and every machine, proved in the kernel. It has no assumption: the terms cover every
  case `Arch_Model` has (a jump to a target with bit 1 set while C is off, misaligned loads and stores,
  faulting accesses and the devices through the interface, division by zero; a CSR access the check
  refuses, every privilege);
- `archTable`, the 62 rows, each with its term and its proof;
- `semOf i`, the term and the fields of an instruction `i` (`none` for the compressed ones and the
  RV64 load LWU, never decoded), and `semOf.sound`.

No term is written by hand. A change to `Arch_Model` that changes an instruction's meaning changes its
term, or breaks this module if the reifier cannot read it.
-/
import LIFTRVSail.ISemIface

namespace LIFTRVSail.ISem

open LIFT.ISem LIFTRVSail.Arch_Model

isem_table archReify archTable semOf : execute where
  | LUI (imm : BitVec 20) (rd : BitVec 5) => .UTYPE imm rd .LUI
  | AUIPC (imm : BitVec 20) (rd : BitVec 5) => .UTYPE imm rd .AUIPC
  | JAL (imm : BitVec 21) (rd : BitVec 5) => .JAL imm rd
  | JALR (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .JALR imm rs1 rd
  | BEQ (imm : BitVec 13) (rs2 : BitVec 5) (rs1 : BitVec 5) => .BTYPE imm rs2 rs1 .BEQ
  | BNE (imm : BitVec 13) (rs2 : BitVec 5) (rs1 : BitVec 5) => .BTYPE imm rs2 rs1 .BNE
  | BLT (imm : BitVec 13) (rs2 : BitVec 5) (rs1 : BitVec 5) => .BTYPE imm rs2 rs1 .BLT
  | BGE (imm : BitVec 13) (rs2 : BitVec 5) (rs1 : BitVec 5) => .BTYPE imm rs2 rs1 .BGE
  | BLTU (imm : BitVec 13) (rs2 : BitVec 5) (rs1 : BitVec 5) => .BTYPE imm rs2 rs1 .BLTU
  | BGEU (imm : BitVec 13) (rs2 : BitVec 5) (rs1 : BitVec 5) => .BTYPE imm rs2 rs1 .BGEU
  | LB (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd false 1
  | LH (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd false 2
  | LW (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd false 4
  | LBU (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd true 1
  | LHU (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd true 2
  | SB (imm : BitVec 12) (rs2 : BitVec 5) (rs1 : BitVec 5) => .STORE imm rs2 rs1 1
  | SH (imm : BitVec 12) (rs2 : BitVec 5) (rs1 : BitVec 5) => .STORE imm rs2 rs1 2
  | SW (imm : BitVec 12) (rs2 : BitVec 5) (rs1 : BitVec 5) => .STORE imm rs2 rs1 4
  | ADDI (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .ITYPE imm rs1 rd .ADDI
  | SLTI (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .ITYPE imm rs1 rd .SLTI
  | SLTIU (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .ITYPE imm rs1 rd .SLTIU
  | XORI (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .ITYPE imm rs1 rd .XORI
  | ORI (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .ITYPE imm rs1 rd .ORI
  | ANDI (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .ITYPE imm rs1 rd .ANDI
  | SLLI (shamt : BitVec 6) (rs1 : BitVec 5) (rd : BitVec 5) => .SHIFTIOP shamt rs1 rd .SLLI
  | SRLI (shamt : BitVec 6) (rs1 : BitVec 5) (rd : BitVec 5) => .SHIFTIOP shamt rs1 rd .SRLI
  | SRAI (shamt : BitVec 6) (rs1 : BitVec 5) (rd : BitVec 5) => .SHIFTIOP shamt rs1 rd .SRAI
  | ADD (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .ADD
  | SUB (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .SUB
  | SLL (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .SLL
  | SLT (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .SLT
  | SLTU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .SLTU
  | XOR (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .XOR
  | SRL (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .SRL
  | SRA (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .SRA
  | OR (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .OR
  | AND (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPE rs2 rs1 rd .AND
  | FENCE (pred : BitVec 4) (succ : BitVec 4) => .FENCE pred succ
  | MUL (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨false, true, true⟩
  | MULH (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨true, true, true⟩
  | MULHSU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨true, true, false⟩
  | MULHU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨true, false, false⟩
  | DIV (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .DIV rs2 rs1 rd false
  | DIVU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .DIV rs2 rs1 rd true
  | REM (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .REM rs2 rs1 rd false
  | REMU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .REM rs2 rs1 rd true
  | CSRRW (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRW
  | CSRRS (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRS
  | CSRRC (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRC
  | CSRRWI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRW
  | CSRRSI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRS
  | CSRRCI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRC
  | ECALL => .ECALL
  | EBREAK => .EBREAK
  | MRET => .MRET
  | SRET => .SRET
  | WFI => .WFI
  | FENCEI => .FENCEI
  | FENCE_TSO => .FENCE_TSO
  | FENCEI_RESERVED (imm : BitVec 12) (rs : BitVec 5) (rd : BitVec 5) => .FENCEI_RESERVED imm rs rd
  | FENCE_RESERVED (fm : BitVec 4) (pred : BitVec 4) (succ : BitVec 4) (rs : BitVec 5) (rd : BitVec 5) =>
      .FENCE_RESERVED fm pred succ rs rd
  | ILLEGAL (w : BitVec 32) => .ILLEGAL w

/-- `Arch_Model.execute` on any of the 62 instruction kinds is the instruction's `ISem` term run on
`Arch_Model`'s machine: the outcome as Sail's `ExecutionResult`, and the same machine. -/
theorem execute_eq_isem {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf i = some x)
    (m : Machine) : execute m i = archRun x.t x.env m :=
  semOf.sound h m

/-- The same, row by row: every row of `archTable`, on any fields and any machine. -/
theorem archTable_sound : ∀ e ∈ archTable, ∀ (env : Env e.Γ) (m : Machine),
    execute m (e.instr env) = archRun e.t env m :=
  fun e _ => e.sound

end LIFTRVSail.ISem
