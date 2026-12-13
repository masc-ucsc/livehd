import LeanRV64IMAC.Xlen
import LeanRV64IMAC.Types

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

/-- Type quantifiers: width : Nat, width ∈ {1, 2, 4, 8, 16} -/
def amo_encoding_valid (width : Nat) (op : amoop) (typ_2 : regidx) (typ_3 : regidx) : SailM Bool := do
  let .Regidx rs2 : regidx := typ_2
  let .Regidx rd : regidx := typ_3
  (pure ((← do
        if ((op == AMOCAS) : Bool)
        then (currentlyEnabled Ext_Zacas)
        else (currentlyEnabled Ext_Zaamo)) && (← do
        if ((width <b 4) : Bool)
        then (currentlyEnabled Ext_Zabha)
        else
          (pure ((width ≤b xlen_bytes) || ((op == AMOCAS) && ((width ≤b (xlen_bytes *i 2)) && (((BitVec.access
                        rs2 0) == 0#1) && ((BitVec.access rd 0) == 0#1)))))))))

def encdec_amoop_forwards (arg_ : amoop) : (BitVec 5) :=
  match arg_ with
  | .AMOSWAP => 0b00001#5
  | .AMOADD => 0b00000#5
  | .AMOXOR => 0b00100#5
  | .AMOAND => 0b01100#5
  | .AMOOR => 0b01000#5
  | .AMOMIN => 0b10000#5
  | .AMOMAX => 0b10100#5
  | .AMOMINU => 0b11000#5
  | .AMOMAXU => 0b11100#5
  | .AMOCAS => 0b00101#5

def encdec_amoop_backwards (arg_ : (BitVec 5)) : SailM amoop := do
  match arg_ with
  | 0b00001 => (pure AMOSWAP)
  | 0b00000 => (pure AMOADD)
  | 0b00100 => (pure AMOXOR)
  | 0b01100 => (pure AMOAND)
  | 0b01000 => (pure AMOOR)
  | 0b10000 => (pure AMOMIN)
  | 0b10100 => (pure AMOMAX)
  | 0b11000 => (pure AMOMINU)
  | 0b11100 => (pure AMOMAXU)
  | 0b00101 => (pure AMOCAS)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def encdec_amoop_forwards_matches (arg_ : amoop) : Bool :=
  match arg_ with
  | .AMOSWAP => true
  | .AMOADD => true
  | .AMOXOR => true
  | .AMOAND => true
  | .AMOOR => true
  | .AMOMIN => true
  | .AMOMAX => true
  | .AMOMINU => true
  | .AMOMAXU => true
  | .AMOCAS => true

def encdec_amoop_backwards_matches (arg_ : (BitVec 5)) : Bool :=
  match arg_ with
  | 0b00001 => true
  | 0b00000 => true
  | 0b00100 => true
  | 0b01100 => true
  | 0b01000 => true
  | 0b10000 => true
  | 0b10100 => true
  | 0b11000 => true
  | 0b11100 => true
  | 0b00101 => true
  | _ => false

def amo_mnemonic_backwards (arg_ : String) : SailM amoop := do
  match arg_ with
  | "amoswap" => (pure AMOSWAP)
  | "amoadd" => (pure AMOADD)
  | "amoxor" => (pure AMOXOR)
  | "amoand" => (pure AMOAND)
  | "amoor" => (pure AMOOR)
  | "amomin" => (pure AMOMIN)
  | "amomax" => (pure AMOMAX)
  | "amominu" => (pure AMOMINU)
  | "amomaxu" => (pure AMOMAXU)
  | "amocas" => (pure AMOCAS)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def amo_mnemonic_forwards_matches (arg_ : amoop) : Bool :=
  match arg_ with
  | .AMOSWAP => true
  | .AMOADD => true
  | .AMOXOR => true
  | .AMOAND => true
  | .AMOOR => true
  | .AMOMIN => true
  | .AMOMAX => true
  | .AMOMINU => true
  | .AMOMAXU => true
  | .AMOCAS => true

def amo_mnemonic_backwards_matches (arg_ : String) : Bool :=
  match arg_ with
  | "amoswap" => true
  | "amoadd" => true
  | "amoxor" => true
  | "amoand" => true
  | "amoor" => true
  | "amomin" => true
  | "amomax" => true
  | "amominu" => true
  | "amomaxu" => true
  | "amocas" => true
  | _ => false

