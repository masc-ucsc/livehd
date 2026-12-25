/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, milestone G5a: `RV32_Arch_Model`'s instruction terms are the reading of Sail's own `execute`

The tables below are the instruction kinds of route 1: the 62 of G1's table (RV32I, M, the CSR and system
instructions) and the 28 compressed ones. For each, `isem_read_table` (`pass/ISA/Shared/LIFT/ISemRead.lean`)
reads Sail's `execute` on the kind's instruction into an `ISem` term, with the configuration of
`ISemSailReadCfg.lean`, and
- checks that the generated module `LIFTRV32Sail/ISemTerms.lean` holds that term (`sem_<NAME>`), node for node; for
  the seven terms with a variable bound by `rdcsr` or `xret` (MRET and the CSR instructions) up to that variable's
  sort, which the module's source spells through the constructor's signature (`.bv S.xlen`, definitionally the
  reading's `.bv 32`). The build fails and prints the term the reading gives when the module's is not the reading. `pass/ISA/Generator/gen_isem_terms.py` writes that
  module from these tables (they are its rows), and `RV32_Arch_Model.execute` runs its terms (`RV32_Arch_Model/Exec.lean`);
- proves Sail's `execute` equal to the term run on Sail's state (`sail_read.<NAME>`), under `Rel` and the
  reading's side condition `ReadSide`, by the bridge's proof (`isem_read_bridge sailReadProof`, kernel-checked).
  MRET and the six CSR instructions are read here and proved in `ISemSailSys.lean` (MRET's proof is given Sail's
  trap return under `Rel`, an existential the generic proof does not open; the CSR proofs case on the access check
  and the source register; as G2's did: `sail_sem_MRET`, `sail_sem_CSRRW` …).

Of the 62, 56 terms are the terms G1 read from `RV32_Arch_Model`'s hand-written bodies, node for node; the six CSR terms
read the CSR where Sail does (only when the instruction reads it), where G1's read it always.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ISemSailReadCfg

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT.ISem

/-- The bridge's proof of each reading (`isem_read_table … prove`): G2's simp set for the system instructions with the
reading's lemmas but those stated in the reading's direction (`wX_bits_i`, `setReg_nextPC_i`: the proof states writes
as G2 does), the reading's lemmas under `Rel` and G2's (`sailIface`'s reads under `Rel`, for the term's side), and
the memory calls of `sailIface` (case-split on both sides, so that one proof covers every access `AccOK` accepts). -/
def sailReadProof : LIFT.ISemReify.BridgeConfig :=
  { sailRead.toBridgeConfig with
    simp := sailBridgeSys.simp ++ sailRead.readSimp.filter (fun n => ![``wX_bits_i, ``setReg_nextPC_i,
      ``sail_get_Mstatus_TW_eq].contains n)
    hypLemmas := sailRead.hypLemmas ++ sailBridgeSys.hypLemmas
    hypUnfold := sailRead.hypUnfold ++ #[``RV32_Arch_Model.creg2reg_idx, ``RV32_Arch_Model.zreg, ``RV32_Arch_Model.ra, ``RV32_Arch_Model.sp,
      ``BitVec.zeroExtend]
    memRead := ``LIFT.ISem.Iface.rdMem
    memReadArgs := (4, 6, 5)
    memWrite := ``LIFT.ISem.Iface.wrMem
    memWriteArgs := (4, 6, 5, 7) }

/-! ## RV32I and M -/

isem_read_table sailRead LIFTRV32Sail.ISem prove sailReadProof sail_read :
    fun (i : RV32_Arch_Model.Instr) (a : RV32_Arch_Model.Machine) (s : St) (_ : Rel a s) (_ : ReadSide a i) =>
    LeanRV32IMC.Functions.execute (Instr.toSail i) s where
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

/-! ## The CSR instructions (proved in `ISemSailSys.lean`) -/

isem_read_table sailRead LIFTRV32Sail.ISem :
    fun (i : RV32_Arch_Model.Instr) (a : RV32_Arch_Model.Machine) (s : St) (_ : Rel a s) (_ : ReadSide a i) =>
    LeanRV32IMC.Functions.execute (Instr.toSail i) s where
  | CSRRW (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRW
  | CSRRS (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRS
  | CSRRC (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRC
  | CSRRWI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRW
  | CSRRSI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRS
  | CSRRCI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRC

/-! ## ECALL and EBREAK -/

isem_read_table sailRead LIFTRV32Sail.ISem prove sailReadProof sail_read :
    fun (i : RV32_Arch_Model.Instr) (a : RV32_Arch_Model.Machine) (s : St) (_ : Rel a s) (_ : ReadSide a i) =>
    LeanRV32IMC.Functions.execute (Instr.toSail i) s where
  | ECALL => .ECALL
  | EBREAK => .EBREAK

/-! ## MRET (proved in `ISemSailSys.lean`) -/

isem_read_table sailRead LIFTRV32Sail.ISem :
    fun (i : RV32_Arch_Model.Instr) (a : RV32_Arch_Model.Machine) (s : St) (_ : Rel a s) (_ : ReadSide a i) =>
    LeanRV32IMC.Functions.execute (Instr.toSail i) s where
  | MRET => .MRET

/-! ## The other system instructions -/

isem_read_table sailRead LIFTRV32Sail.ISem prove sailReadProof sail_read :
    fun (i : RV32_Arch_Model.Instr) (a : RV32_Arch_Model.Machine) (s : St) (_ : Rel a s) (_ : ReadSide a i) =>
    LeanRV32IMC.Functions.execute (Instr.toSail i) s where
  | SRET => .SRET
  | WFI => .WFI
  | FENCEI => .FENCEI
  | FENCE_TSO => .FENCE_TSO
  | FENCEI_RESERVED (imm : BitVec 12) (rs : BitVec 5) (rd : BitVec 5) => .FENCEI_RESERVED imm rs rd
  | FENCE_RESERVED (fm : BitVec 4) (pred : BitVec 4) (succ : BitVec 4) (rs : BitVec 5) (rd : BitVec 5) =>
      .FENCE_RESERVED fm pred succ rs rd
  | ILLEGAL (w : BitVec 32) => .ILLEGAL w

/-! ## The compressed instructions -/

isem_read_table sailRead LIFTRV32Sail.ISem prove sailReadProof sail_read :
    fun (i : RV32_Arch_Model.Instr) (a : RV32_Arch_Model.Machine) (s : St) (_ : Rel a s) (_ : ReadSide a i) =>
    LeanRV32IMC.Functions.execute (Instr.toSail i) s where
  | C_ILLEGAL (h : BitVec 16) => .C_ILLEGAL h
  | C_NOP (imm : BitVec 6) => .C_NOP imm
  | C_ADDI4SPN (rdc : BitVec 3) (nzimm : BitVec 8) => .C_ADDI4SPN rdc nzimm
  | C_LW (uimm : BitVec 5) (rsc : BitVec 3) (rdc : BitVec 3) => .C_LW uimm rsc rdc
  | C_SW (uimm : BitVec 5) (rsc1 : BitVec 3) (rsc2 : BitVec 3) => .C_SW uimm rsc1 rsc2
  | C_ADDI (imm : BitVec 6) (rsd : BitVec 5) => .C_ADDI imm rsd
  | C_JAL (imm : BitVec 11) => .C_JAL imm
  | C_LI (imm : BitVec 6) (rd : BitVec 5) => .C_LI imm rd
  | C_ADDI16SP (imm : BitVec 6) => .C_ADDI16SP imm
  | C_LUI (imm : BitVec 6) (rd : BitVec 5) => .C_LUI imm rd
  | C_SRLI (shamt : BitVec 6) (rsd : BitVec 3) => .C_SRLI shamt rsd
  | C_SRAI (shamt : BitVec 6) (rsd : BitVec 3) => .C_SRAI shamt rsd
  | C_ANDI (imm : BitVec 6) (rsd : BitVec 3) => .C_ANDI imm rsd
  | C_SUB (rsd : BitVec 3) (rs2 : BitVec 3) => .C_SUB rsd rs2
  | C_XOR (rsd : BitVec 3) (rs2 : BitVec 3) => .C_XOR rsd rs2
  | C_OR (rsd : BitVec 3) (rs2 : BitVec 3) => .C_OR rsd rs2
  | C_AND (rsd : BitVec 3) (rs2 : BitVec 3) => .C_AND rsd rs2
  | C_J (imm : BitVec 11) => .C_J imm
  | C_BEQZ (imm : BitVec 8) (rs : BitVec 3) => .C_BEQZ imm rs
  | C_BNEZ (imm : BitVec 8) (rs : BitVec 3) => .C_BNEZ imm rs
  | C_SLLI (shamt : BitVec 6) (rsd : BitVec 5) => .C_SLLI shamt rsd
  | C_LWSP (uimm : BitVec 6) (rd : BitVec 5) => .C_LWSP uimm rd
  | C_SWSP (uimm : BitVec 6) (rs2 : BitVec 5) => .C_SWSP uimm rs2
  | C_JR (rs1 : BitVec 5) => .C_JR rs1
  | C_JALR (rs1 : BitVec 5) => .C_JALR rs1
  | C_MV (rd : BitVec 5) (rs2 : BitVec 5) => .C_MV rd rs2
  | C_EBREAK => .C_EBREAK
  | C_ADD (rsd : BitVec 5) (rs2 : BitVec 5) => .C_ADD rsd rs2

/-! ## The readings, by the dispatches -/

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- **Sail's `execute` is each generated term run on Sail's state** (milestone G5a): for every instruction of
`semOf`'s table, under `Rel` and the reading's side condition `ReadSide` (an even jump target; a load or store in
RAM, at a device register, misaligned or faulting), Sail's `execute` on its image is `sailRun` of its term. The
rows are the reading's theorems (`sail_read.<NAME>`) and, for MRET and the six CSR instructions, `ISemSailSys.lean`'s. One
statement for the accesses G2 proved in four (`sail_semOf_sound`, `_dev`, `_mis`, `_fault`). -/
theorem sail_semOf_read {i : RV32_Arch_Model.Instr} {x : Inst LIFTRV.isemSig RV32_Arch_Model.ExceptionType}
    (hx : LIFTRV32Sail.ISem.semOf i = some x) (h : Rel a s) (hs : ReadSide a i) :
    LeanRV32IMC.Functions.execute (Instr.toSail i) s = sailRun x.t x.env s := by
  unfold LIFTRV32Sail.ISem.semOf at hx
  split at hx
  all_goals first
    | contradiction
    | (cases hx; first
      | sys_sound
      | (with_reducible apply sail_read.LUI <;> assumption)
      | (with_reducible apply sail_read.AUIPC <;> assumption)
      | (with_reducible apply sail_read.JAL <;> assumption)
      | (with_reducible apply sail_read.JALR <;> assumption)
      | (with_reducible apply sail_read.BEQ <;> assumption)
      | (with_reducible apply sail_read.BNE <;> assumption)
      | (with_reducible apply sail_read.BLT <;> assumption)
      | (with_reducible apply sail_read.BGE <;> assumption)
      | (with_reducible apply sail_read.BLTU <;> assumption)
      | (with_reducible apply sail_read.BGEU <;> assumption)
      | (with_reducible apply sail_read.LB <;> assumption)
      | (with_reducible apply sail_read.LH <;> assumption)
      | (with_reducible apply sail_read.LW <;> assumption)
      | (with_reducible apply sail_read.LBU <;> assumption)
      | (with_reducible apply sail_read.LHU <;> assumption)
      | (with_reducible apply sail_read.SB <;> assumption)
      | (with_reducible apply sail_read.SH <;> assumption)
      | (with_reducible apply sail_read.SW <;> assumption)
      | (with_reducible apply sail_read.ADDI <;> assumption)
      | (with_reducible apply sail_read.SLTI <;> assumption)
      | (with_reducible apply sail_read.SLTIU <;> assumption)
      | (with_reducible apply sail_read.XORI <;> assumption)
      | (with_reducible apply sail_read.ORI <;> assumption)
      | (with_reducible apply sail_read.ANDI <;> assumption)
      | (with_reducible apply sail_read.SLLI <;> assumption)
      | (with_reducible apply sail_read.SRLI <;> assumption)
      | (with_reducible apply sail_read.SRAI <;> assumption)
      | (with_reducible apply sail_read.ADD <;> assumption)
      | (with_reducible apply sail_read.SUB <;> assumption)
      | (with_reducible apply sail_read.SLL <;> assumption)
      | (with_reducible apply sail_read.SLT <;> assumption)
      | (with_reducible apply sail_read.SLTU <;> assumption)
      | (with_reducible apply sail_read.XOR <;> assumption)
      | (with_reducible apply sail_read.SRL <;> assumption)
      | (with_reducible apply sail_read.SRA <;> assumption)
      | (with_reducible apply sail_read.OR <;> assumption)
      | (with_reducible apply sail_read.AND <;> assumption)
      | (with_reducible apply sail_read.FENCE <;> assumption)
      | (with_reducible apply sail_read.MUL <;> assumption)
      | (with_reducible apply sail_read.MULH <;> assumption)
      | (with_reducible apply sail_read.MULHSU <;> assumption)
      | (with_reducible apply sail_read.MULHU <;> assumption)
      | (with_reducible apply sail_read.DIV <;> assumption)
      | (with_reducible apply sail_read.DIVU <;> assumption)
      | (with_reducible apply sail_read.REM <;> assumption)
      | (with_reducible apply sail_read.REMU <;> assumption)
      | (with_reducible apply sail_read.ECALL <;> assumption)
      | (with_reducible apply sail_read.EBREAK <;> assumption)
      | (with_reducible apply sail_read.SRET <;> assumption)
      | (with_reducible apply sail_read.WFI <;> assumption)
      | (with_reducible apply sail_read.FENCEI <;> assumption)
      | (with_reducible apply sail_read.FENCE_TSO <;> assumption)
      | (with_reducible apply sail_read.FENCEI_RESERVED <;> assumption)
      | (with_reducible apply sail_read.FENCE_RESERVED <;> assumption)
      | (with_reducible apply sail_read.ILLEGAL <;> assumption))

/-- **Sail's `execute` on a compressed instruction is its own generated term** (`semOfC`, read off Sail's
`execute_C_*`) run on Sail's state, under `Rel` and the reading's side condition (its base instruction's): the
reading's theorems `sail_read.C_<NAME>`, by the dispatch. -/
theorem sail_semOfC_read {c : RV32_Arch_Model.Instr} {x : Inst LIFTRV.isemSig RV32_Arch_Model.ExceptionType}
    (hx : LIFTRV32Sail.ISem.semOfC c = some x) (h : Rel a s) (hs : ReadSide a c) :
    LeanRV32IMC.Functions.execute (Instr.toSail c) s = sailRun x.t x.env s := by
  unfold LIFTRV32Sail.ISem.semOfC at hx
  split at hx
  all_goals first
    | contradiction
    | (cases hx; first
      | (with_reducible apply sail_read.C_ILLEGAL <;> assumption)
      | (with_reducible apply sail_read.C_NOP <;> assumption)
      | (with_reducible apply sail_read.C_ADDI4SPN <;> assumption)
      | (with_reducible apply sail_read.C_LW <;> assumption)
      | (with_reducible apply sail_read.C_SW <;> assumption)
      | (with_reducible apply sail_read.C_ADDI <;> assumption)
      | (with_reducible apply sail_read.C_JAL <;> assumption)
      | (with_reducible apply sail_read.C_LI <;> assumption)
      | (with_reducible apply sail_read.C_ADDI16SP <;> assumption)
      | (with_reducible apply sail_read.C_LUI <;> assumption)
      | (with_reducible apply sail_read.C_SRLI <;> assumption)
      | (with_reducible apply sail_read.C_SRAI <;> assumption)
      | (with_reducible apply sail_read.C_ANDI <;> assumption)
      | (with_reducible apply sail_read.C_SUB <;> assumption)
      | (with_reducible apply sail_read.C_XOR <;> assumption)
      | (with_reducible apply sail_read.C_OR <;> assumption)
      | (with_reducible apply sail_read.C_AND <;> assumption)
      | (with_reducible apply sail_read.C_J <;> assumption)
      | (with_reducible apply sail_read.C_BEQZ <;> assumption)
      | (with_reducible apply sail_read.C_BNEZ <;> assumption)
      | (with_reducible apply sail_read.C_SLLI <;> assumption)
      | (with_reducible apply sail_read.C_LWSP <;> assumption)
      | (with_reducible apply sail_read.C_SWSP <;> assumption)
      | (with_reducible apply sail_read.C_JR <;> assumption)
      | (with_reducible apply sail_read.C_JALR <;> assumption)
      | (with_reducible apply sail_read.C_MV <;> assumption)
      | (with_reducible apply sail_read.C_EBREAK <;> assumption)
      | (with_reducible apply sail_read.C_ADD <;> assumption))

end LIFTRV32Sail.Sail_Bridge
