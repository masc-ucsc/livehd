import LeanRV64IMAC.Prelude
import LeanRV64IMAC.Errors
import LeanRV64IMAC.Types
import LeanRV64IMAC.SysRegs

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

def undefined_landing_pad_expectation (_ : Unit) : SailM landing_pad_expectation := do
  (internal_pick [NO_LP_EXPECTED, LP_EXPECTED])

/-- Type quantifiers: arg_ : Nat, 0 ≤ arg_ ∧ arg_ ≤ 1 -/
def landing_pad_expectation_of_num (arg_ : Nat) : landing_pad_expectation :=
  match arg_ with
  | 0 => NO_LP_EXPECTED
  | _ => LP_EXPECTED

def num_of_landing_pad_expectation (arg_ : landing_pad_expectation) : Int :=
  match arg_ with
  | .NO_LP_EXPECTED => 0
  | .LP_EXPECTED => 1

def landing_pad_bits_forwards (arg_ : (BitVec 1)) : landing_pad_expectation :=
  match arg_ with
  | 0 => NO_LP_EXPECTED
  | _ => LP_EXPECTED

def landing_pad_bits_backwards (arg_ : landing_pad_expectation) : (BitVec 1) :=
  match arg_ with
  | .NO_LP_EXPECTED => 0#1
  | .LP_EXPECTED => 1#1

def landing_pad_bits_forwards_matches (arg_ : (BitVec 1)) : Bool :=
  match arg_ with
  | 0 => true
  | 1 => true
  | _ => false

def landing_pad_bits_backwards_matches (arg_ : landing_pad_expectation) : Bool :=
  match arg_ with
  | .NO_LP_EXPECTED => true
  | .LP_EXPECTED => true

def update_elp_state (rs1 : regidx) : SailM Unit := do
  if ((← (currentlyEnabled Ext_Zicfilp)) : Bool)
  then
    (do
      let is_software_guarded_branch := (rs1 == (Regidx (zero_extend (m := 5) 0x7#4)))
      let is_return :=
        ((rs1 == (Regidx (zero_extend (m := 5) 0x1#4))) || (rs1 == (Regidx
              (zero_extend (m := 5) 0x5#4))))
      writeReg elp (bool_to_bits ((not is_software_guarded_branch) && (not is_return))))
  else (pure ())

def is_landing_pad_expected (_ : Unit) : SailM Bool := do
  (pure ((← readReg elp) == (landing_pad_bits_backwards LP_EXPECTED)))

def reset_elp (_ : Unit) : SailM Unit := do
  writeReg elp (landing_pad_bits_backwards NO_LP_EXPECTED)

def zicfilp_preserve_elp_on_trap (x : Privilege) : SailM Unit := do
  match x with
  | .Machine =>
    writeReg mstatus (Sail.BitVec.updateSubrange (← readReg mstatus) 41 41 (← readReg elp))
  | .Supervisor =>
    writeReg mstatus (Sail.BitVec.updateSubrange (← readReg mstatus) 23 23 (← readReg elp))
  | .User => (internal_error "extensions/cfi/zicfilp_regs.sail" 71 "Invalid privilege level")
  | .VirtualSupervisor =>
    (internal_error "extensions/cfi/zicfilp_regs.sail" 72 "Hypervisor extension not supported")
  | .VirtualUser =>
    (internal_error "extensions/cfi/zicfilp_regs.sail" 73 "Hypervisor extension not supported")
  (reset_elp ())

def zicfilp_restore_elp_on_xret (xret : xRET_type) (y : Privilege) : SailM Unit := do
  let pelp ← (( do
    match xret with
    | .mRET =>
      (do
        let pelp ← do (pure (_get_Mstatus_MPELP (← readReg mstatus)))
        writeReg mstatus (Sail.BitVec.updateSubrange (← readReg mstatus) 41 41
          (landing_pad_bits_backwards NO_LP_EXPECTED))
        (pure pelp))
    | .sRET =>
      (do
        let pelp ← do (pure (_get_Mstatus_SPELP (← readReg mstatus)))
        writeReg mstatus (Sail.BitVec.updateSubrange (← readReg mstatus) 23 23
          (landing_pad_bits_backwards NO_LP_EXPECTED))
        (pure pelp)) ) : SailM (BitVec 1) )
  writeReg elp (← do
    if ((← (get_xLPE y)) : Bool)
    then (pure pelp)
    else (pure (landing_pad_bits_backwards NO_LP_EXPECTED)))

