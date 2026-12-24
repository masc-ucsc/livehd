/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 1): `RV64_Arch_Model`'s instruction terms are the reading of Sail's own RV64 `execute`

The tables below are the RV64 instruction kinds of stage 1: RV64I, M, A (Zaamo, Zalrsc), the CSR and system
instructions (101 kinds) and the compressed ones (34). For each, `isem_read_table` (`pass/ISA/Shared/LIFT/ISemRead.lean`)
reads Sail's `execute` on the kind's instruction into an `ISem` term, with the configuration of `ReadCfg.lean`
(Sail's own state as the reference), and
- checks that the generated module `LIFTRV64Sail/ISemTerms.lean` holds that term (`sem_<NAME>`), node for node
  (`pass/ISA/Generator/gen_isem_terms.py --profile rv64imac` writes that module from these tables, one dispatch per
  table);
- proves Sail's `execute` equal to the term run on Sail's state (`sail_read64.<NAME>`), under `SailPrim` (the
  equations of Sail's primitive actions on the state the instruction starts from, `Prim.lean`) and the reading's
  side condition `ReadSide`, by the bridge's proof (`isem_read_bridge sailReadProof64`, kernel-checked): 126 kinds
  in the tables, and SC.W and SC.D below them (the same proof after a case on the reservation: the loop does not
  split the `if` on it in Sail's `vmem_write` result, which sits in a `match` discriminant). 128 kinds here.

**The six CSR kinds and MRET** (CSRRW, CSRRS, CSRRC and their immediate forms): their terms read Sail's CSR file and
trap return as `ISem`'s CSR read, write and `xret`. They are read and checked here, and proved in `Sys.lean`, by the
same proof given Sail's `read_CSR`, `write_CSR` and `exception_handler` as equations through `sailIface64` (the fields
`SailPrim.rdCsr`, `SailPrim.wrCsr`, `SailPrim.mret`), as route 1's RV32 `ISemSailSys.lean` does under `Rel`. All 135
kinds are proved.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.ReadCfg
import LIFTRV64Sail.ISemTerms

set_option linter.unusedSimpArgs false
set_option maxRecDepth 4000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem

/-! ## RV64I: the upper immediates, jumps, branches, loads and stores -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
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
  | LD (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd false 8
  | LBU (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd true 1
  | LHU (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd true 2
  | LWU (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .LOAD imm rs1 rd true 4
  | SB (imm : BitVec 12) (rs2 : BitVec 5) (rs1 : BitVec 5) => .STORE imm rs2 rs1 1
  | SH (imm : BitVec 12) (rs2 : BitVec 5) (rs1 : BitVec 5) => .STORE imm rs2 rs1 2
  | SW (imm : BitVec 12) (rs2 : BitVec 5) (rs1 : BitVec 5) => .STORE imm rs2 rs1 4
  | SD (imm : BitVec 12) (rs2 : BitVec 5) (rs1 : BitVec 5) => .STORE imm rs2 rs1 8

/-! ## RV64I: the register-immediate and register-register operations -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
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

/-! ## RV64I: the word operations -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | ADDIW (imm : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .ADDIW imm rs1 rd
  | ADDW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPEW rs2 rs1 rd .ADDW
  | SUBW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPEW rs2 rs1 rd .SUBW
  | SLLW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPEW rs2 rs1 rd .SLLW
  | SRLW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPEW rs2 rs1 rd .SRLW
  | SRAW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .RTYPEW rs2 rs1 rd .SRAW
  | SLLIW (shamt : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .SHIFTIWOP shamt rs1 rd .SLLIW
  | SRLIW (shamt : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .SHIFTIWOP shamt rs1 rd .SRLIW
  | SRAIW (shamt : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .SHIFTIWOP shamt rs1 rd .SRAIW

/-! ## FENCE, read and checked; proved below with a case on FIOM -/

isem_read_table sailRead64 LIFTRV64Sail.ISem :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | FENCE (pred : BitVec 4) (succ : BitVec 4) => .FENCE pred succ

/-- **FENCE, proved by a case on FIOM first.** With S and U, whether FIOM is active depends on the privilege and on
`menvcfg`/`senvcfg` (`SailPrim.fiom`). FIOM off: the bridge's proof, as in stage 1. FIOM on: the fence sets are
composite terms, too many for the proof loop's case analysis; every case of Sail's `match` on them is a barrier
(`pure ()`), so the cases collapse (`ite_self`) and Sail's `execute` retires with the state unchanged, as the term
(`.ret`) does. -/
theorem sail_read64.FENCE (pred succ : BitVec 4) (s : St) (hp : SailPrim s) (_ : ReadSide s (.FENCE pred succ)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.FENCE pred succ)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_FENCE (.cons pred (.cons succ .nil)) s := by
  cases hf : sailFiom s
  · isem_read_bridge sailReadProof64
  · simp only [sailRun64, sailRes, LIFTRV64Sail.ISem.toResult, resToSail, LIFTRV64Sail.ISem.sem_FENCE, Stmt.run,
      Stmt.exec, Instr.toSail, LeanRV64IMAC.Functions.execute, execute_FENCE, sail_bind_apply, hp.fiom, hf,
      Sail.ConcurrencyInterfaceV1.sail_barrier, PreSail.ConcurrencyInterfaceV1.sail_barrier, ite_self, sail_pure_apply,
      LeanRV64IMAC.Functions.RETIRE_SUCCESS]

/-! ## M -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | MUL (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨false, true, true⟩
  | MULH (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨true, true, true⟩
  | MULHSU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨true, true, false⟩
  | MULHU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MUL rs2 rs1 rd ⟨true, false, false⟩
  | DIV (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .DIV rs2 rs1 rd false
  | DIVU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .DIV rs2 rs1 rd true
  | REM (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .REM rs2 rs1 rd false
  | REMU (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .REM rs2 rs1 rd true
  | MULW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .MULW rs2 rs1 rd
  | DIVW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .DIVW rs2 rs1 rd false
  | DIVUW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .DIVW rs2 rs1 rd true
  | REMW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .REMW rs2 rs1 rd false
  | REMUW (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .REMW rs2 rs1 rd true

/-! ## A: the AMOs (Zaamo) -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | AMOSWAP_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOSWAP aq rl rs2 rs1 4 rd
  | AMOSWAP_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOSWAP aq rl rs2 rs1 8 rd
  | AMOADD_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOADD aq rl rs2 rs1 4 rd
  | AMOADD_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOADD aq rl rs2 rs1 8 rd
  | AMOXOR_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOXOR aq rl rs2 rs1 4 rd
  | AMOXOR_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOXOR aq rl rs2 rs1 8 rd
  | AMOAND_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOAND aq rl rs2 rs1 4 rd
  | AMOAND_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOAND aq rl rs2 rs1 8 rd
  | AMOOR_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOOR aq rl rs2 rs1 4 rd
  | AMOOR_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOOR aq rl rs2 rs1 8 rd
  | AMOMIN_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMIN aq rl rs2 rs1 4 rd
  | AMOMIN_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMIN aq rl rs2 rs1 8 rd
  | AMOMAX_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMAX aq rl rs2 rs1 4 rd
  | AMOMAX_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMAX aq rl rs2 rs1 8 rd
  | AMOMINU_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMINU aq rl rs2 rs1 4 rd
  | AMOMINU_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMINU aq rl rs2 rs1 8 rd
  | AMOMAXU_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMAXU aq rl rs2 rs1 4 rd
  | AMOMAXU_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .AMO .AMOMAXU aq rl rs2 rs1 8 rd

/-! ## A: LR (Zalrsc) -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | LR_W (aq : Bool) (rl : Bool) (rs1 : BitVec 5) (rd : BitVec 5) => .LOADRES aq rl rs1 4 rd
  | LR_D (aq : Bool) (rl : Bool) (rs1 : BitVec 5) (rd : BitVec 5) => .LOADRES aq rl rs1 8 rd

/-! ## A: SC (Zalrsc), read and checked; proved below with a case on the reservation -/

isem_read_table sailRead64 LIFTRV64Sail.ISem :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | SC_W (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .STORECON aq rl rs2 rs1 4 rd
  | SC_D (aq : Bool) (rl : Bool) (rs2 : BitVec 5) (rs1 : BitVec 5) (rd : BitVec 5) => .STORECON aq rl rs2 rs1 8 rd

/-- **SC, proved by a case on its translation and on the reservation check first.** The bridge's proof loop does not
split the `if` on the reservation in Sail's `vmem_write` result (it sits in a `match` discriminant); given the result
of the translation (the write of 0 bytes: a fault, or the state after it) and the check's value as hypotheses, the
same proof closes each case. The statements are the table's (`sail_read64.<NAME>`). -/
theorem sail_read64.SC_W (aq rl : Bool) (rs2 rs1 rd : BitVec 5) (s : St) (_ : SailPrim s)
    (_ : ReadSide s (.STORECON aq rl rs2 rs1 4 rd)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.STORECON aq rl rs2 rs1 4 rd)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_SC_W (.cons aq (.cons rl (.cons rs2 (.cons rs1 (.cons rd .nil))))) s := by
  rcases hw : sailIface64.wrMem s 0 (sailRdReg s rs1) 0#0 with ⟨_ | e, s1⟩
  all_goals
    by_cases hc : (sailRdCsr (sailIface64.wrCsr s1 LIFTRV64Sail.ISem.resChkCsr (sailRdReg s rs1)) 2240#12 == 1#64) = true
    · isem_read_bridge sailReadProof64
    · isem_read_bridge sailReadProof64

theorem sail_read64.SC_D (aq rl : Bool) (rs2 rs1 rd : BitVec 5) (s : St) (_ : SailPrim s)
    (_ : ReadSide s (.STORECON aq rl rs2 rs1 8 rd)) :
    LeanRV64IMAC.Functions.execute (Instr.toSail (.STORECON aq rl rs2 rs1 8 rd)) s =
      sailRun64 LIFTRV64Sail.ISem.sem_SC_D (.cons aq (.cons rl (.cons rs2 (.cons rs1 (.cons rd .nil))))) s := by
  rcases hw : sailIface64.wrMem s 0 (sailRdReg s rs1) 0#0 with ⟨_ | e, s1⟩
  all_goals
    by_cases hc : (sailRdCsr (sailIface64.wrCsr s1 LIFTRV64Sail.ISem.resChkCsr (sailRdReg s rs1)) 2240#12 == 1#64) = true
    · isem_read_bridge sailReadProof64
    · isem_read_bridge sailReadProof64

/-! ## The CSR instructions, read and checked; proved in `Sys.lean` -/

isem_read_table sailRead64 LIFTRV64Sail.ISem :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | CSRRW (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRW
  | CSRRS (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRS
  | CSRRC (csr : BitVec 12) (rs1 : BitVec 5) (rd : BitVec 5) => .CSRReg csr rs1 rd .CSRRC
  | CSRRWI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRW
  | CSRRSI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRS
  | CSRRCI (csr : BitVec 12) (imm : BitVec 5) (rd : BitVec 5) => .CSRImm csr imm rd .CSRRC

/-! ## ECALL and EBREAK -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | ECALL => .ECALL
  | EBREAK => .EBREAK

/-! ## MRET, read and checked; proved in `Sys.lean` -/

isem_read_table sailRead64 LIFTRV64Sail.ISem :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | MRET => .MRET

/-! ## The other system instructions -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | SRET => .SRET
  | WFI => .WFI
  | SFENCE_VMA (rs1 : BitVec 5) (rs2 : BitVec 5) => .SFENCE_VMA rs1 rs2
  | FENCEI => .FENCEI
  | FENCE_TSO => .FENCE_TSO
  | FENCEI_RESERVED (imm : BitVec 12) (rs : BitVec 5) (rd : BitVec 5) => .FENCEI_RESERVED imm rs rd
  | FENCE_RESERVED (fm : BitVec 4) (pred : BitVec 4) (succ : BitVec 4) (rs : BitVec 5) (rd : BitVec 5) =>
      .FENCE_RESERVED fm pred succ rs rd
  | ILLEGAL (w : BitVec 32) => .ILLEGAL w

/-! ## The compressed instructions -/

isem_read_table sailRead64 LIFTRV64Sail.ISem prove sailReadProof64 sail_read64 :
    fun (i : RV64_Arch_Model.Instr) (s : St) (_ : SailPrim s) (_ : ReadSide s i) =>
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s where
  | C_ILLEGAL (h : BitVec 16) => .C_ILLEGAL h
  | C_NOP (imm : BitVec 6) => .C_NOP imm
  | C_ADDI4SPN (rdc : BitVec 3) (nzimm : BitVec 8) => .C_ADDI4SPN rdc nzimm
  | C_LW (uimm : BitVec 5) (rsc : BitVec 3) (rdc : BitVec 3) => .C_LW uimm rsc rdc
  | C_LD (uimm : BitVec 5) (rsc : BitVec 3) (rdc : BitVec 3) => .C_LD uimm rsc rdc
  | C_SW (uimm : BitVec 5) (rsc1 : BitVec 3) (rsc2 : BitVec 3) => .C_SW uimm rsc1 rsc2
  | C_SD (uimm : BitVec 5) (rsc1 : BitVec 3) (rsc2 : BitVec 3) => .C_SD uimm rsc1 rsc2
  | C_ADDI (imm : BitVec 6) (rsd : BitVec 5) => .C_ADDI imm rsd
  | C_ADDIW (imm : BitVec 6) (rsd : BitVec 5) => .C_ADDIW imm rsd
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
  | C_SUBW (rsd : BitVec 3) (rs2 : BitVec 3) => .C_SUBW rsd rs2
  | C_ADDW (rsd : BitVec 3) (rs2 : BitVec 3) => .C_ADDW rsd rs2
  | C_J (imm : BitVec 11) => .C_J imm
  | C_BEQZ (imm : BitVec 8) (rs : BitVec 3) => .C_BEQZ imm rs
  | C_BNEZ (imm : BitVec 8) (rs : BitVec 3) => .C_BNEZ imm rs
  | C_SLLI (shamt : BitVec 6) (rsd : BitVec 5) => .C_SLLI shamt rsd
  | C_LWSP (uimm : BitVec 6) (rd : BitVec 5) => .C_LWSP uimm rd
  | C_LDSP (uimm : BitVec 6) (rd : BitVec 5) => .C_LDSP uimm rd
  | C_SWSP (uimm : BitVec 6) (rs2 : BitVec 5) => .C_SWSP uimm rs2
  | C_SDSP (uimm : BitVec 6) (rs2 : BitVec 5) => .C_SDSP uimm rs2
  | C_JR (rs1 : BitVec 5) => .C_JR rs1
  | C_JALR (rs1 : BitVec 5) => .C_JALR rs1
  | C_MV (rd : BitVec 5) (rs2 : BitVec 5) => .C_MV rd rs2
  | C_EBREAK => .C_EBREAK
  | C_ADD (rsd : BitVec 5) (rs2 : BitVec 5) => .C_ADD rsd rs2

end LIFTRV64Sail.Sail_Bridge
