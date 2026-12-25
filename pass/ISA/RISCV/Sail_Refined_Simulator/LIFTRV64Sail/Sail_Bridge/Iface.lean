/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), the bridge: Sail's RV64 state as an `ISem` state

Route 1's RV32 bridge (`LIFTRV32Sail/Sail_Bridge/ISemSail.lean`) gives Sail's state an `ISem` interface from Sail's
own operations (`sailIface`). This module does the same for the RV64IMAC model (`LeanRV64IMAC`): `sailIface64`.
- the pc, the fall-through pc: Sail's `PC` and `nextPC`; a pc update writes `nextPC`;
- registers: the value of Sail's `rX_bits` and the state of its `wX_bits`;
- memory: a read is Sail's `translateAddr` for a data read (its result; the state is not kept) and `mem_read` at
  the physical address; a write is `translateAddr` for a data write (its state kept: the TLB fill) and
  `mem_write_value` at the physical address (a write of 0 bytes: the translation only);
- CSRs: Sail's `read_CSR` and the state after `write_CSR`; at the effect numbers of `RV64_Arch_Model`'s interface
  (`ISemIface.lean`): the reservation of LR/SC (0x8C0 the valid bit as 1 or 0, 0x8C1 the address; a write of the
  address stores its translation), Sail's registers `lift_reservation_valid` and `lift_reservation`; the TLB fill of
  a read's or an AMO's translation (0x8C2, 0x8C3: the state of `translateAddr`); the reservation check of SC
  (0x8C4); SRET's trap return (0x8C5: the state of `exception_handler … CTL_SRET`); SFENCE.VMA's flush (0x8C6: the
  state of `flush_TLB`);
- the privilege: `sailPriv`, Sail's `cur_privilege` as the routes' `LIFTRV.Priv` (a virtual privilege, which no
  state of this configuration holds, reads as Machine); the CSR access check: Sail's `check_CSR`; the trap
  return: Sail's `exception_handler … CTL_MRET`.

A read that fails in Sail (a register missing from its map) gives a default here: the interface is pure.

It also holds the renamings between `RV64_Arch_Model`'s types and Sail's (`Instr.toSail`, `excToSail`, `resToSail`) and
Sail's monad by rewriting (`sail_bind_apply`), as RV32's `Sail_Bridge/{State,Instr,ISemSailReify}.lean` do.

Built by lake only: it imports the Sail model.
-/
import LeanRV64IMAC
import LIFT.ISemRead
import LIFTRV64Sail.ISemIface
import LIFTRV64Sail.Sail_Oracle.Start

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (isemSig64 resValidCsr resAddrCsr xlatRCsr xlatRWCsr resChkCsr sretCsr sfenceCsr sfenceEnc
  sfenceAsid sfenceAddr toResult)

abbrev St := LIFTRV64Sail.Sail_Oracle.St

/-! ## Sail's state and its primitive effects -/

def St.setReg (s : St) (r : Register) (v : RegisterType r) : St := { s with regs := s.regs.insert r v }

theorem readReg_of_get {r : Register} {v : RegisterType r} {s : St} (h : s.regs.get? r = some v) :
    (PreSail.readReg r : SailM (RegisterType r)) s = EStateM.Result.ok v s := by
  simp [PreSail.readReg, h, bind, EStateM.bind, get, getThe, MonadStateOf.get, EStateM.get, pure,
    EStateM.pure]

theorem writeReg_eq (r : Register) (v : RegisterType r) (s : St) :
    (PreSail.writeReg r v : SailM PUnit) s = EStateM.Result.ok () (s.setReg r v) := by
  simp [PreSail.writeReg, St.setReg, modify, modifyGet, MonadStateOf.modifyGet, EStateM.modifyGet]

/-! ## Sail's monad, by rewriting -/

theorem sail_bind_apply {α β : Type} (x : SailM α) (f : α → SailM β) (s : St) :
    (x >>= f) s = match x s with
      | .ok a s' => f a s'
      | .error e s' => .error e s' := by
  show EStateM.bind x f s = _
  cases h : x s <;> simp only [EStateM.bind, h]

theorem sail_pure_apply {α : Type} (a : α) (s : St) : (pure a : SailM α) s = .ok a s := rfl

theorem assert_true (m : String) : (PreSail.assert true m : SailM Unit) = pure () := rfl

/-! ## The renamings -/

def uopToSail : RV64_Arch_Model.uop → uop
  | .LUI => .LUI | .AUIPC => .AUIPC
def bopToSail : RV64_Arch_Model.bop → bop
  | .BEQ => .BEQ | .BNE => .BNE | .BLT => .BLT | .BGE => .BGE | .BLTU => .BLTU | .BGEU => .BGEU
def iopToSail : RV64_Arch_Model.iop → iop
  | .ADDI => .ADDI | .SLTI => .SLTI | .SLTIU => .SLTIU | .XORI => .XORI | .ORI => .ORI | .ANDI => .ANDI
def sopToSail : RV64_Arch_Model.sop → sop
  | .SLLI => .SLLI | .SRLI => .SRLI | .SRAI => .SRAI
def ropToSail : RV64_Arch_Model.rop → rop
  | .ADD => .ADD | .SUB => .SUB | .SLL => .SLL | .SLT => .SLT | .SLTU => .SLTU | .XOR => .XOR | .SRL => .SRL
  | .SRA => .SRA | .OR => .OR | .AND => .AND
def ropwToSail : RV64_Arch_Model.ropw → ropw
  | .ADDW => .ADDW | .SUBW => .SUBW | .SLLW => .SLLW | .SRLW => .SRLW | .SRAW => .SRAW
def sopwToSail : RV64_Arch_Model.sopw → sopw
  | .SLLIW => .SLLIW | .SRLIW => .SRLIW | .SRAIW => .SRAIW
def csropToSail : RV64_Arch_Model.csrop → csrop
  | .CSRRW => .CSRRW | .CSRRS => .CSRRS | .CSRRC => .CSRRC
def amoopToSail : RV64_Arch_Model.amoop → amoop
  | .AMOSWAP => .AMOSWAP | .AMOADD => .AMOADD | .AMOXOR => .AMOXOR | .AMOAND => .AMOAND | .AMOOR => .AMOOR
  | .AMOMIN => .AMOMIN | .AMOMAX => .AMOMAX | .AMOMINU => .AMOMINU | .AMOMAXU => .AMOMAXU | .AMOCAS => .AMOCAS
def mulopToSail (m : RV64_Arch_Model.mul_op) : mul_op :=
  { high := m.high, signed_rs1 := m.signed_rs1, signed_rs2 := m.signed_rs2 }

/-- `RV64_Arch_Model`'s instruction as Sail's. -/
def Instr.toSail : RV64_Arch_Model.Instr → instruction
  | .UTYPE imm rd op => .UTYPE (imm, .Regidx rd, uopToSail op)
  | .JAL imm rd => .JAL (imm, .Regidx rd)
  | .JALR imm rs1 rd => .JALR (imm, .Regidx rs1, .Regidx rd)
  | .BTYPE imm rs2 rs1 op => .BTYPE (imm, .Regidx rs2, .Regidx rs1, bopToSail op)
  | .ITYPE imm rs1 rd op => .ITYPE (imm, .Regidx rs1, .Regidx rd, iopToSail op)
  | .SHIFTIOP shamt rs1 rd op => .SHIFTIOP (shamt, .Regidx rs1, .Regidx rd, sopToSail op)
  | .RTYPE rs2 rs1 rd op => .RTYPE (.Regidx rs2, .Regidx rs1, .Regidx rd, ropToSail op)
  | .LOAD imm rs1 rd u width => .LOAD (imm, .Regidx rs1, .Regidx rd, u, (width : Int))
  | .STORE imm rs2 rs1 width => .STORE (imm, .Regidx rs2, .Regidx rs1, (width : Int))
  | .ADDIW imm rs1 rd => .ADDIW (imm, .Regidx rs1, .Regidx rd)
  | .RTYPEW rs2 rs1 rd op => .RTYPEW (.Regidx rs2, .Regidx rs1, .Regidx rd, ropwToSail op)
  | .SHIFTIWOP shamt rs1 rd op => .SHIFTIWOP (shamt, .Regidx rs1, .Regidx rd, sopwToSail op)
  | .FENCE pred succ => .FENCE (pred, succ)
  | .FENCE_TSO => .FENCE_TSO ()
  | .ECALL => .ECALL ()
  | .MRET => .MRET ()
  | .SRET => .SRET ()
  | .EBREAK => .EBREAK ()
  | .WFI => .WFI ()
  | .SFENCE_VMA rs1 rs2 => .SFENCE_VMA (.Regidx rs1, .Regidx rs2)
  | .FENCE_RESERVED fm pred succ rs rd => .FENCE_RESERVED (fm, pred, succ, .Regidx rs, .Regidx rd)
  | .FENCEI_RESERVED imm rs rd => .FENCEI_RESERVED (imm, .Regidx rs, .Regidx rd)
  | .AMO op aq rl rs2 rs1 width rd => .AMO (amoopToSail op, aq, rl, .Regidx rs2, .Regidx rs1, (width : Int), .Regidx rd)
  | .LOADRES aq rl rs1 width rd => .LOADRES (aq, rl, .Regidx rs1, (width : Int), .Regidx rd)
  | .STORECON aq rl rs2 rs1 width rd => .STORECON (aq, rl, .Regidx rs2, .Regidx rs1, (width : Int), .Regidx rd)
  | .MUL rs2 rs1 rd op => .MUL (.Regidx rs2, .Regidx rs1, .Regidx rd, mulopToSail op)
  | .DIV rs2 rs1 rd u => .DIV (.Regidx rs2, .Regidx rs1, .Regidx rd, u)
  | .REM rs2 rs1 rd u => .REM (.Regidx rs2, .Regidx rs1, .Regidx rd, u)
  | .MULW rs2 rs1 rd => .MULW (.Regidx rs2, .Regidx rs1, .Regidx rd)
  | .DIVW rs2 rs1 rd u => .DIVW (.Regidx rs2, .Regidx rs1, .Regidx rd, u)
  | .REMW rs2 rs1 rd u => .REMW (.Regidx rs2, .Regidx rs1, .Regidx rd, u)
  | .CSRReg csr rs1 rd op => .CSRReg (csr, .Regidx rs1, .Regidx rd, csropToSail op)
  | .CSRImm csr imm rd op => .CSRImm (csr, imm, .Regidx rd, csropToSail op)
  | .FENCEI => .FENCEI ()
  | .ILLEGAL w => .ILLEGAL w
  | .C_ILLEGAL h => .C_ILLEGAL h
  | .C_NOP imm => .C_NOP imm
  | .C_ADDI4SPN rdc nzimm => .C_ADDI4SPN (.Cregidx rdc, nzimm)
  | .C_LW uimm rsc rdc => .C_LW (uimm, .Cregidx rsc, .Cregidx rdc)
  | .C_LD uimm rsc rdc => .C_LD (uimm, .Cregidx rsc, .Cregidx rdc)
  | .C_SW uimm rsc1 rsc2 => .C_SW (uimm, .Cregidx rsc1, .Cregidx rsc2)
  | .C_SD uimm rsc1 rsc2 => .C_SD (uimm, .Cregidx rsc1, .Cregidx rsc2)
  | .C_ADDI imm rsd => .C_ADDI (imm, .Regidx rsd)
  | .C_ADDIW imm rsd => .C_ADDIW (imm, .Regidx rsd)
  | .C_LI imm rd => .C_LI (imm, .Regidx rd)
  | .C_ADDI16SP imm => .C_ADDI16SP imm
  | .C_LUI imm rd => .C_LUI (imm, .Regidx rd)
  | .C_SRLI shamt rsd => .C_SRLI (shamt, .Cregidx rsd)
  | .C_SRAI shamt rsd => .C_SRAI (shamt, .Cregidx rsd)
  | .C_ANDI imm rsd => .C_ANDI (imm, .Cregidx rsd)
  | .C_SUB rsd rs2 => .C_SUB (.Cregidx rsd, .Cregidx rs2)
  | .C_XOR rsd rs2 => .C_XOR (.Cregidx rsd, .Cregidx rs2)
  | .C_OR rsd rs2 => .C_OR (.Cregidx rsd, .Cregidx rs2)
  | .C_AND rsd rs2 => .C_AND (.Cregidx rsd, .Cregidx rs2)
  | .C_SUBW rsd rs2 => .C_SUBW (.Cregidx rsd, .Cregidx rs2)
  | .C_ADDW rsd rs2 => .C_ADDW (.Cregidx rsd, .Cregidx rs2)
  | .C_J imm => .C_J imm
  | .C_BEQZ imm rs => .C_BEQZ (imm, .Cregidx rs)
  | .C_BNEZ imm rs => .C_BNEZ (imm, .Cregidx rs)
  | .C_SLLI shamt rsd => .C_SLLI (shamt, .Regidx rsd)
  | .C_LWSP uimm rd => .C_LWSP (uimm, .Regidx rd)
  | .C_LDSP uimm rd => .C_LDSP (uimm, .Regidx rd)
  | .C_SWSP uimm rs2 => .C_SWSP (uimm, .Regidx rs2)
  | .C_SDSP uimm rs2 => .C_SDSP (uimm, .Regidx rs2)
  | .C_JR rs1 => .C_JR (.Regidx rs1)
  | .C_JALR rs1 => .C_JALR (.Regidx rs1)
  | .C_MV rd rs2 => .C_MV (.Regidx rd, .Regidx rs2)
  | .C_EBREAK => .C_EBREAK ()
  | .C_ADD rsd rs2 => .C_ADD (.Regidx rsd, .Regidx rs2)

def privToSail : LIFTRV.Priv → Privilege
  | .user => .User
  | .supervisor => .Supervisor
  | .machine => .Machine

def excToSail : RV64_Arch_Model.ExceptionType → ExceptionType
  | .E_Fetch_Addr_Align => .E_Fetch_Addr_Align ()
  | .E_Fetch_Access_Fault => .E_Fetch_Access_Fault ()
  | .E_Illegal_Instr => .E_Illegal_Instr ()
  | .E_Breakpoint => .E_Breakpoint ()
  | .E_Load_Addr_Align => .E_Load_Addr_Align ()
  | .E_Load_Access_Fault => .E_Load_Access_Fault ()
  | .E_SAMO_Addr_Align => .E_SAMO_Addr_Align ()
  | .E_SAMO_Access_Fault => .E_SAMO_Access_Fault ()
  | .E_U_EnvCall => .E_U_EnvCall ()
  | .E_S_EnvCall => .E_S_EnvCall ()
  | .E_M_EnvCall => .E_M_EnvCall ()
  | .E_Fetch_Page_Fault => .E_Fetch_Page_Fault ()
  | .E_Load_Page_Fault => .E_Load_Page_Fault ()
  | .E_SAMO_Page_Fault => .E_SAMO_Page_Fault ()

/-- Sail's exception as `RV64_Arch_Model`'s; the causes `RV64_Arch_Model` has no constructor for never arise in this
configuration (they map to an access fault). -/
def excOfSail : ExceptionType → RV64_Arch_Model.ExceptionType
  | .E_Fetch_Addr_Align () => .E_Fetch_Addr_Align
  | .E_Fetch_Access_Fault () => .E_Fetch_Access_Fault
  | .E_Illegal_Instr () => .E_Illegal_Instr
  | .E_Breakpoint () => .E_Breakpoint
  | .E_Load_Addr_Align () => .E_Load_Addr_Align
  | .E_Load_Access_Fault () => .E_Load_Access_Fault
  | .E_SAMO_Addr_Align () => .E_SAMO_Addr_Align
  | .E_SAMO_Access_Fault () => .E_SAMO_Access_Fault
  | .E_U_EnvCall () => .E_U_EnvCall
  | .E_S_EnvCall () => .E_S_EnvCall
  | .E_M_EnvCall () => .E_M_EnvCall
  | .E_Fetch_Page_Fault () => .E_Fetch_Page_Fault
  | .E_Load_Page_Fault () => .E_Load_Page_Fault
  | .E_SAMO_Page_Fault () => .E_SAMO_Page_Fault
  | _ => .E_Load_Access_Fault

def ctlToSail : RV64_Arch_Model.ctl_result → ctl_result
  | .CTL_TRAP e => .CTL_TRAP { trap := excToSail e.trap, excinfo := e.excinfo, ext := none }
  | .CTL_SRET => .CTL_SRET ()
  | .CTL_MRET => .CTL_MRET ()

def resToSail : RV64_Arch_Model.ExecutionResult → ExecutionResult
  | .Retire_Success => .Retire_Success ()
  | .Enter_Wait .WAIT_WFI => .Enter_Wait .WAIT_WFI
  | .Illegal_Instruction => .Illegal_Instruction ()
  | .Trap p ctl pc => .Trap (privToSail p, ctlToSail ctl, pc)
  | .Memory_Exception v e => .Memory_Exception (.Virtaddr v, excToSail e)

/-! ## The interface -/

/-- The value a Sail action returns on `s`; `d` when it fails. -/
def readOr {α : Type} (x : SailM α) (d : α) (s : St) : α :=
  match x s with
  | .ok v _ => v
  | .error _ _ => d

theorem readOr_of_ok {α : Type} {x : SailM α} {d : α} {s s' : St} {v : α} (h : x s = .ok v s') :
    readOr x d s = v := by
  simp only [readOr, h]

/-- The state of a Sail action on `s` (its result dropped; the state on failure too). -/
def stateOf {α : Type} (x : SailM α) (s : St) : St :=
  match x s with
  | .ok _ s' => s'
  | .error _ s' => s'

def sailPc (s : St) : BitVec 64 := readOr (PreSail.readReg Register.PC : SailM (BitVec 64)) 0#64 s
def sailNpc (s : St) : BitVec 64 := readOr (PreSail.readReg Register.nextPC : SailM (BitVec 64)) 0#64 s
/-- Register `r` (Sail's `rX_bits`). -/
def sailRdReg (s : St) (r : BitVec 5) : BitVec 64 := readOr (rX_bits (regidx.Regidx r)) 0#64 s
/-- Sail's `cur_privilege` as the routes' privilege. -/
def sailPriv (s : St) : LIFTRV.Priv :=
  match readOr (PreSail.readReg Register.cur_privilege : SailM Privilege) .Machine s with
  | .User => .user
  | .Supervisor => .supervisor
  | _ => .machine

/-- Sail's translation of `a` for the access type `acc`: the physical address or the fault (a failure in Sail's
monad: an access fault of the access type). -/
def sailXlat (s : St) (a : BitVec 64) (acc : AccessType Unit) : Sail.Result (BitVec 64) ExceptionType :=
  match translateAddr (.Virtaddr a) acc s with
  | .ok (.Ok (.Physaddr pa, _)) _ => .Ok pa
  | .ok (.Err (e, _)) _ => .Err e
  | .error _ _ => .Err (.E_Load_Access_Fault ())

/-- The state after Sail's translation of `a` for `acc` (its TLB fill). -/
def sailFill (s : St) (a : BitVec 64) (acc : AccessType Unit) : St := stateOf (translateAddr (.Virtaddr a) acc) s

/-- CSR `c`; the reservation at its two numbers; the other effect numbers read 0. -/
def sailRdCsr (s : St) (c : BitVec 12) : BitVec 64 :=
  if c == resValidCsr then
    (if readOr (PreSail.readReg Register.lift_reservation_valid : SailM Bool) false s then 1#64 else 0#64)
  else if c == resAddrCsr then readOr (PreSail.readReg Register.lift_reservation : SailM (BitVec 64)) 0#64 s
  else if c == xlatRCsr || c == xlatRWCsr || c == resChkCsr || c == sretCsr || c == sfenceCsr then 0#64
  else readOr (read_CSR c) 0#64 s

/-- Write CSR `c` (Sail's `write_CSR`), and the effects at their numbers. -/
def sailWrCsr (s : St) (c : BitVec 12) (v : BitVec 64) : St :=
  if c == resValidCsr then s.setReg .lift_reservation_valid (v != 0#64)
  else if c == resAddrCsr then
    s.setReg .lift_reservation (match sailXlat s v (AccessType.Read Data) with | .Ok pa => pa | .Err _ => v)
  else if c == xlatRCsr then sailFill s v (AccessType.Read Data)
  else if c == xlatRWCsr then sailFill s v (AccessType.ReadWrite (Data, Data))
  else if c == resChkCsr then
    s.setReg .lift_reservation_valid
      (readOr (PreSail.readReg Register.lift_reservation_valid : SailM Bool) false s &&
        match sailXlat s v (AccessType.Write Data) with
        | .Ok pa => readOr (PreSail.readReg Register.lift_reservation : SailM (BitVec 64)) 0#64 s == pa
        | .Err _ => false)
  else if c == sretCsr then
    stateOf (LeanRV64IMAC.Functions.exception_handler .Supervisor (ctl_result.CTL_SRET ())
      (readOr (PreSail.readReg Register.PC : SailM (BitVec 64)) 0#64 s)) s
  else if c == sfenceCsr then stateOf (flush_TLB (sfenceAsid v) (sfenceAddr v)) s
  else stateOf (write_CSR c v) s

/-- A data read of `n` bytes at the virtual address `a`: Sail's translation (its state dropped), then `mem_read`. -/
def sailRdMem (s : St) (n : Nat) (a : BitVec 64) : Except RV64_Arch_Model.ExceptionType (BitVec (8 * n)) :=
  match sailXlat s a (AccessType.Read Data) with
  | .Err e => .error (excOfSail e)
  | .Ok pa => match mem_read (AccessType.Read Data) (.Physaddr pa) n false false false s with
    | .ok (.Ok v) _ => .ok v
    | .ok (.Err e) _ => .error (excOfSail e)
    | .error _ _ => .error .E_Load_Access_Fault

/-- A data write of `n` bytes at the virtual address `a`: Sail's translation (its state kept), then
`mem_write_value`; 0 bytes: the translation only. -/
def sailWrMem (s : St) (n : Nat) (a : BitVec 64) (v : BitVec (8 * n)) : Option RV64_Arch_Model.ExceptionType × St :=
  match translateAddr (.Virtaddr a) (AccessType.Write Data) s with
  | .ok (.Err (e, _)) s' => (some (excOfSail e), s')
  | .ok (.Ok (pa, _)) s' =>
    if n == 0 then (none, s')
    else match mem_write_value pa n v false false false s' with
      | .ok (.Ok _) s'' => (none, s'')
      | .ok (.Err e) s'' => (some (excOfSail e), s'')
      | .error _ s'' => (some .E_SAMO_Access_Fault, s'')
  | .error _ s' => (some .E_SAMO_Access_Fault, s')

/-- Sail's CSR access check at a privilege (the interface's at the state's privilege). -/
def sailCheck (s : St) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) : Bool :=
  readOr (LeanRV64IMAC.Functions.check_CSR c (privToSail p) w) false s

/-- Sail's RV64 state, seen through `ISem`'s interface. -/
def sailIface64 : Iface isemSig64 RV64_Arch_Model.ExceptionType St where
  pc := sailPc
  npc := sailNpc
  setPc s v := s.setReg .nextPC v
  rdReg := sailRdReg
  wrReg s r v := stateOf (wX_bits (regidx.Regidx r) v) s
  rdMem := sailRdMem
  wrMem := sailWrMem
  rdCsr := sailRdCsr
  wrCsr := sailWrCsr
  priv s := (RV64_Arch_Model.privLevel_to_bits (sailPriv s)).setWidth 64
  csrOK s c w := sailCheck s c (sailPriv s) w
  xret s := match ((PreSail.readReg Register.cur_privilege : SailM Privilege) >>= fun p =>
      (PreSail.readReg Register.PC : SailM (BitVec 64)) >>= fun pc =>
      LeanRV64IMAC.Functions.exception_handler p (ctl_result.CTL_MRET ()) pc) s with
    | .ok v s' => (v, s')
    | .error _ s' => (0#64, s')

/-- An outcome as Sail's result. -/
def sailRes (o : Outcome RV64_Arch_Model.ExceptionType 64) : ExecutionResult := resToSail (toResult o)

/-- An `ISem` term run on Sail's state, as a Sail action's result. -/
def sailRun64 {Γ : List Ty} (t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ) (env : Env Γ) (s : St) :
    EStateM.Result (Sail.Error exception) St ExecutionResult :=
  let r := t.run sailIface64 env s
  .ok (sailRes r.1) r.2

end LIFTRV64Sail.Sail_Bridge
