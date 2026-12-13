import Sail
import LeanRV64IMAC.Defs
import LeanRV64IMAC.Specialization
import LeanRV64IMAC.FakeReal
import LeanRV64IMAC.RiscvExtrasLIFT64

set_option maxHeartbeats 1_000_000_000
set_option maxRecDepth 1_000_000
set_option linter.unusedVariables false
set_option match.ignoreUnusedAlts true

open Sail
open ConcurrencyInterfaceV1

namespace LeanRV64IMAC.Functions

open xRET_type
open wxfunct6
open wvxfunct6
open wvvfunct6
open wvfunct6
open write_kind
open wmvxfunct6
open wmvvfunct6
open vxsgfunct6
open vxmsfunct6
open vxmfunct6
open vxmcfunct6
open vxfunct6
open vxcmpfunct6
open vvmsfunct6
open vvmfunct6
open vvmcfunct6
open vvfunct6
open vvcmpfunct6
open vregno
open vregidx
open vmlsop
open vlewidth
open visgfunct6
open virtaddr
open vimsfunct6
open vimfunct6
open vimcfunct6
open vifunct6
open vicmpfunct6
open vfwunary0
open vfunary1
open vfunary0
open vfnunary0
open vextfunct6
open uop
open sopw
open sop
open rounding_mode
open ropw
open rop
open rmvvfunct6
open rivvfunct6
open rfvvfunct6
open regno
open regidx
open read_kind
open pmpAddrMatch
open physaddr
open option
open nxsfunct6
open nxfunct6
open nvsfunct6
open nvfunct6
open nisfunct6
open nifunct6
open mvxmafunct6
open mvxfunct6
open mvvmafunct6
open mvvfunct6
open mmfunct6
open maskfunct3
open landing_pad_expectation
open iop
open instruction
open fwvvmafunct6
open fwvvfunct6
open fwvfunct6
open fwvfmafunct6
open fwvffunct6
open fwffunct6
open fvvmfunct6
open fvvmafunct6
open fvvfunct6
open fvfmfunct6
open fvfmafunct6
open fvffunct6
open fregno
open fregidx
open f_un_x_op_H
open f_un_x_op_D
open f_un_rm_xf_op_S
open f_un_rm_xf_op_H
open f_un_rm_xf_op_D
open f_un_rm_fx_op_S
open f_un_rm_fx_op_H
open f_un_rm_fx_op_D
open f_un_rm_ff_op_S
open f_un_rm_ff_op_H
open f_un_rm_ff_op_D
open f_un_op_x_S
open f_un_op_f_S
open f_un_f_op_H
open f_un_f_op_D
open f_madd_op_S
open f_madd_op_H
open f_madd_op_D
open f_bin_x_op_H
open f_bin_x_op_D
open f_bin_rm_op_S
open f_bin_rm_op_H
open f_bin_rm_op_D
open f_bin_op_x_S
open f_bin_op_f_S
open f_bin_f_op_H
open f_bin_f_op_D
open extension
open exception
open ctl_result
open csrop
open cregidx
open cfregidx
open bop
open barrier_kind
open amoop
open agtype
open WaitReason
open TrapVectorMode
open Step
open Software_Check_Code
open SWCheckCodes
open SATPMode
open Register
open Privilege
open PmpAddrMatchType
open PTW_Error
open PTE_Check
open InterruptType
open ISA_Format
open HartState
open FetchResult
open Ext_DataAddr_Check
open ExtStatus
open ExecutionResult
open ExceptionType
open Architecture
open AccessType

def undefined_uop (_ : Unit) : SailM uop := do
  (internal_pick [LUI, AUIPC])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 1 -/
def uop_of_num (arg_ : Nat) : uop :=
  match arg_ with
  | 0 => LUI
  | _ => AUIPC

def num_of_uop (arg_ : uop) : Int :=
  match arg_ with
  | .LUI => 0
  | .AUIPC => 1

def undefined_bop (_ : Unit) : SailM bop := do
  (internal_pick [BEQ, BNE, BLT, BGE, BLTU, BGEU])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 5 -/
def bop_of_num (arg_ : Nat) : bop :=
  match arg_ with
  | 0 => BEQ
  | 1 => BNE
  | 2 => BLT
  | 3 => BGE
  | 4 => BLTU
  | _ => BGEU

def num_of_bop (arg_ : bop) : Int :=
  match arg_ with
  | .BEQ => 0
  | .BNE => 1
  | .BLT => 2
  | .BGE => 3
  | .BLTU => 4
  | .BGEU => 5

def undefined_iop (_ : Unit) : SailM iop := do
  (internal_pick [ADDI, SLTI, SLTIU, XORI, ORI, ANDI])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 5 -/
def iop_of_num (arg_ : Nat) : iop :=
  match arg_ with
  | 0 => ADDI
  | 1 => SLTI
  | 2 => SLTIU
  | 3 => XORI
  | 4 => ORI
  | _ => ANDI

def num_of_iop (arg_ : iop) : Int :=
  match arg_ with
  | .ADDI => 0
  | .SLTI => 1
  | .SLTIU => 2
  | .XORI => 3
  | .ORI => 4
  | .ANDI => 5

def undefined_sop (_ : Unit) : SailM sop := do
  (internal_pick [SLLI, SRLI, SRAI])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 2 -/
def sop_of_num (arg_ : Nat) : sop :=
  match arg_ with
  | 0 => SLLI
  | 1 => SRLI
  | _ => SRAI

def num_of_sop (arg_ : sop) : Int :=
  match arg_ with
  | .SLLI => 0
  | .SRLI => 1
  | .SRAI => 2

def undefined_rop (_ : Unit) : SailM rop := do
  (internal_pick [ADD, SUB, SLL, SLT, SLTU, XOR, SRL, SRA, OR, AND])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 9 -/
def rop_of_num (arg_ : Nat) : rop :=
  match arg_ with
  | 0 => ADD
  | 1 => SUB
  | 2 => SLL
  | 3 => SLT
  | 4 => SLTU
  | 5 => XOR
  | 6 => SRL
  | 7 => SRA
  | 8 => OR
  | _ => AND

def num_of_rop (arg_ : rop) : Int :=
  match arg_ with
  | .ADD => 0
  | .SUB => 1
  | .SLL => 2
  | .SLT => 3
  | .SLTU => 4
  | .XOR => 5
  | .SRL => 6
  | .SRA => 7
  | .OR => 8
  | .AND => 9

def undefined_ropw (_ : Unit) : SailM ropw := do
  (internal_pick [ADDW, SUBW, SLLW, SRLW, SRAW])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 4 -/
def ropw_of_num (arg_ : Nat) : ropw :=
  match arg_ with
  | 0 => ADDW
  | 1 => SUBW
  | 2 => SLLW
  | 3 => SRLW
  | _ => SRAW

def num_of_ropw (arg_ : ropw) : Int :=
  match arg_ with
  | .ADDW => 0
  | .SUBW => 1
  | .SLLW => 2
  | .SRLW => 3
  | .SRAW => 4

def undefined_sopw (_ : Unit) : SailM sopw := do
  (internal_pick [SLLIW, SRLIW, SRAIW])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 2 -/
def sopw_of_num (arg_ : Nat) : sopw :=
  match arg_ with
  | 0 => SLLIW
  | 1 => SRLIW
  | _ => SRAIW

def num_of_sopw (arg_ : sopw) : Int :=
  match arg_ with
  | .SLLIW => 0
  | .SRLIW => 1
  | .SRAIW => 2

