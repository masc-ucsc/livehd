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

def encdec_mul_op_forwards (arg_ : mul_op) : SailM (BitVec 3) := do
  match arg_ with
  | { high := false, signed_rs1 := true, signed_rs2 := true } => (pure 0b000#3)
  | { high := true, signed_rs1 := true, signed_rs2 := true } => (pure 0b001#3)
  | { high := true, signed_rs1 := true, signed_rs2 := false } => (pure 0b010#3)
  | { high := true, signed_rs1 := false, signed_rs2 := false } => (pure 0b011#3)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def encdec_mul_op_backwards (arg_ : (BitVec 3)) : SailM mul_op := do
  match arg_ with
  | 0b000 =>
    (pure { high := false
            signed_rs1 := true
            signed_rs2 := true })
  | 0b001 =>
    (pure { high := true
            signed_rs1 := true
            signed_rs2 := true })
  | 0b010 =>
    (pure { high := true
            signed_rs1 := true
            signed_rs2 := false })
  | 0b011 =>
    (pure { high := true
            signed_rs1 := false
            signed_rs2 := false })
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def encdec_mul_op_forwards_matches (arg_ : mul_op) : Bool :=
  match arg_ with
  | { high := false, signed_rs1 := true, signed_rs2 := true } => true
  | { high := true, signed_rs1 := true, signed_rs2 := true } => true
  | { high := true, signed_rs1 := true, signed_rs2 := false } => true
  | { high := true, signed_rs1 := false, signed_rs2 := false } => true
  | _ => false

def encdec_mul_op_backwards_matches (arg_ : (BitVec 3)) : Bool :=
  match arg_ with
  | 0b000 => true
  | 0b001 => true
  | 0b010 => true
  | 0b011 => true
  | _ => false

def mul_mnemonic_backwards (arg_ : String) : SailM mul_op := do
  match arg_ with
  | "mul" =>
    (pure { high := false
            signed_rs1 := true
            signed_rs2 := true })
  | "mulh" =>
    (pure { high := true
            signed_rs1 := true
            signed_rs2 := true })
  | "mulhsu" =>
    (pure { high := true
            signed_rs1 := true
            signed_rs2 := false })
  | "mulhu" =>
    (pure { high := true
            signed_rs1 := false
            signed_rs2 := false })
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def mul_mnemonic_forwards_matches (arg_ : mul_op) : Bool :=
  match arg_ with
  | { high := false, signed_rs1 := true, signed_rs2 := true } => true
  | { high := true, signed_rs1 := true, signed_rs2 := true } => true
  | { high := true, signed_rs1 := true, signed_rs2 := false } => true
  | { high := true, signed_rs1 := false, signed_rs2 := false } => true
  | _ => false

def mul_mnemonic_backwards_matches (arg_ : String) : Bool :=
  match arg_ with
  | "mul" => true
  | "mulh" => true
  | "mulhsu" => true
  | "mulhu" => true
  | _ => false

