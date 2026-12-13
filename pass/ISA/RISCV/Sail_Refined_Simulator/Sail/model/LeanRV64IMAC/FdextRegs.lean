import LeanRV64IMAC.Flow
import LeanRV64IMAC.Prelude
import LeanRV64IMAC.Flen
import LeanRV64IMAC.Extensions
import LeanRV64IMAC.Types
import LeanRV64IMAC.Callbacks
import LeanRV64IMAC.Regs
import LeanRV64IMAC.FregType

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

/-- Type quantifiers: n : Nat, n ≥ 0, n ∈ {16, 32, 64, 128} -/
def canonical_NaN {n : _} : (BitVec n) :=
  match n with
  | 16 => (0#1 +++ ((ones (n := 5)) +++ (1#1 +++ (zeros (n := 9)))))
  | 32 => (0#1 +++ ((ones (n := 8)) +++ (1#1 +++ (zeros (n := 22)))))
  | 64 => (0#1 +++ ((ones (n := 11)) +++ (1#1 +++ (zeros (n := 51)))))
  | _ => (0#1 +++ ((ones (n := 15)) +++ (1#1 +++ (zeros (n := 111)))))

def canonical_NaN_H (_ : Unit) : (BitVec 16) :=
  (canonical_NaN (n := 16))

def canonical_NaN_S (_ : Unit) : (BitVec 32) :=
  (canonical_NaN (n := 32))

def canonical_NaN_D (_ : Unit) : (BitVec 64) :=
  (canonical_NaN (n := 64))

def canonical_NaN_Q (_ : Unit) : (BitVec 128) :=
  (canonical_NaN (n := 128))

/-- Type quantifiers: k_n : Nat, k_n ≥ 0, n : Nat, n ≥ 0, k_n ≤ n -/
def nan_box {n : _} (x : (BitVec k_n)) : (BitVec n) :=
  ((ones (n := (n -i (Sail.BitVec.length x)))) +++ x)

/-- Type quantifiers: k_n : Nat, k_n ≥ 0, m : Nat, m ≥ 0, m ∈ {16, 32, 64, 128} ∧ k_n ≥ m -/
def nan_unbox {m : _} (x : (BitVec k_n)) : (BitVec m) :=
  if (((Sail.BitVec.length x) == m) : Bool)
  then x
  else
    (if (((Sail.BitVec.extractLsb x ((Sail.BitVec.length x) -i 1) m) == (ones
           (n := ((((Sail.BitVec.length x) -i 1) -i m) +i 1)))) : Bool)
    then (Sail.BitVec.extractLsb x (m -i 1) 0)
    else (canonical_NaN (n := m)))

def fregidx_bits (app_0 : fregidx) : (BitVec 5) :=
  let .Fregidx r := app_0
  r

def cfregidx_to_fregidx (app_0 : cfregidx) : fregidx :=
  let .Cfregidx b := app_0
  (Fregidx (0b01#2 +++ b))

def encdec_cfreg_forwards (arg_ : cfregidx) : (BitVec 3) :=
  match arg_ with
  | .Cfregidx r => r

def encdec_cfreg_backwards (arg_ : (BitVec 3)) : cfregidx :=
  match arg_ with
  | r => (Cfregidx r)

def encdec_cfreg_forwards_matches (arg_ : cfregidx) : Bool :=
  match arg_ with
  | .Cfregidx r => true

def encdec_cfreg_backwards_matches (arg_ : (BitVec 3)) : Bool :=
  match arg_ with
  | r => true

def fregidx_to_regidx (app_0 : fregidx) : regidx :=
  let .Fregidx b := app_0
  (Regidx (trunc (m := 5) b))

def encdec_freg_forwards (arg_ : fregidx) : (BitVec 5) :=
  match arg_ with
  | .Fregidx r => r

def encdec_freg_backwards (arg_ : (BitVec 5)) : fregidx :=
  match arg_ with
  | r => (Fregidx r)

def encdec_freg_forwards_matches (arg_ : fregidx) : Bool :=
  match arg_ with
  | .Fregidx r => true

def encdec_freg_backwards_matches (arg_ : (BitVec 5)) : Bool :=
  match arg_ with
  | r => true

def freg_write_callback (x_0 : fregidx) (x_1 : (BitVec (if ( false  : Bool) then 8 else 4 * 8))) : Unit :=
  ()

def dirty_fd_context (_ : Unit) : SailM Unit := do
  (PreSail.assert (hartSupports Ext_F) "extensions/FD/fdext_regs.sail:110.28-110.29" : SailM Unit)
  writeReg mstatus (Sail.BitVec.updateSubrange (← readReg mstatus) 14 13 (extStatus_to_bits Dirty))
  writeReg mstatus (Sail.BitVec.updateSubrange (← readReg mstatus) (64 -i 1) (64 -i 1) 1#1)
  (long_csr_write_callback "mstatus" "mstatush" (← readReg mstatus))

def dirty_fd_context_if_present (_ : Unit) : SailM Unit := do
  (PreSail.assert (neq_bool (hartSupports Ext_F) (hartSupports Ext_Zfinx)) "extensions/FD/fdext_regs.sail:117.55-117.56" : SailM Unit)
  if ((hartSupports Ext_F) : Bool)
  then (dirty_fd_context ())
  else (pure ())

def rF (app_0 : fregno) : SailM (BitVec (if ( false  : Bool) then 8 else 4 * 8)) := do
  let .Fregno r := app_0
  (PreSail.assert (hartSupports Ext_F) "extensions/FD/fdext_regs.sail:122.28-122.29" : SailM Unit)
  let v ← (( do
    match r with
    | 0 => readReg f0
    | 1 => readReg f1
    | 2 => readReg f2
    | 3 => readReg f3
    | 4 => readReg f4
    | 5 => readReg f5
    | 6 => readReg f6
    | 7 => readReg f7
    | 8 => readReg f8
    | 9 => readReg f9
    | 10 => readReg f10
    | 11 => readReg f11
    | 12 => readReg f12
    | 13 => readReg f13
    | 14 => readReg f14
    | 15 => readReg f15
    | 16 => readReg f16
    | 17 => readReg f17
    | 18 => readReg f18
    | 19 => readReg f19
    | 20 => readReg f20
    | 21 => readReg f21
    | 22 => readReg f22
    | 23 => readReg f23
    | 24 => readReg f24
    | 25 => readReg f25
    | 26 => readReg f26
    | 27 => readReg f27
    | 28 => readReg f28
    | 29 => readReg f29
    | 30 => readReg f30
    | 31 => readReg f31
    | _ =>
      (do
        (PreSail.assert false "invalid floating point register number" : SailM Unit)
        throw Error.Exit) ) : SailM fregtype )
  (pure (fregval_from_freg v))

def wF (typ_0 : fregno) (in_v : (BitVec (if ( false  : Bool) then 8 else 4 * 8))) : SailM Unit := do
  let .Fregno r : fregno := typ_0
  (PreSail.assert (hartSupports Ext_F) "extensions/FD/fdext_regs.sail:163.28-163.29" : SailM Unit)
  let v := (fregval_into_freg in_v)
  match r with
  | 0 => writeReg f0 v
  | 1 => writeReg f1 v
  | 2 => writeReg f2 v
  | 3 => writeReg f3 v
  | 4 => writeReg f4 v
  | 5 => writeReg f5 v
  | 6 => writeReg f6 v
  | 7 => writeReg f7 v
  | 8 => writeReg f8 v
  | 9 => writeReg f9 v
  | 10 => writeReg f10 v
  | 11 => writeReg f11 v
  | 12 => writeReg f12 v
  | 13 => writeReg f13 v
  | 14 => writeReg f14 v
  | 15 => writeReg f15 v
  | 16 => writeReg f16 v
  | 17 => writeReg f17 v
  | 18 => writeReg f18 v
  | 19 => writeReg f19 v
  | 20 => writeReg f20 v
  | 21 => writeReg f21 v
  | 22 => writeReg f22 v
  | 23 => writeReg f23 v
  | 24 => writeReg f24 v
  | 25 => writeReg f25 v
  | 26 => writeReg f26 v
  | 27 => writeReg f27 v
  | 28 => writeReg f28 v
  | 29 => writeReg f29 v
  | 30 => writeReg f30 v
  | _ => writeReg f31 v
  let _ : Unit := (freg_write_callback (Fregidx (to_bits (l := 5) r)) in_v)
  (dirty_fd_context ())

def rF_bits (app_0 : fregidx) : SailM (BitVec (if ( false  : Bool) then 8 else 4 * 8)) := do
  let .Fregidx i := app_0
  (rF (Fregno (BitVec.toNatInt i)))

def wF_bits (typ_0 : fregidx) (data : (BitVec (if ( false  : Bool) then 8 else 4 * 8))) : SailM Unit := do
  let .Fregidx i : fregidx := typ_0
  (wF (Fregno (BitVec.toNatInt i)) data)

def rF_BF16 (i : fregidx) : SailM (BitVec 16) := do
  (pure (nan_unbox (m := 16) (← (rF_bits i))))

def wF_BF16 (i : fregidx) (data : (BitVec 16)) : SailM Unit := do
  (wF_bits i (nan_box (n := (4 *i 8)) data))

def rF_H (i : fregidx) : SailM (BitVec 16) := do
  (PreSail.assert (flen ≥b 16) "extensions/FD/fdext_regs.sail:224.19-224.20" : SailM Unit)
  (PreSail.assert ((hartSupports Ext_F) && (not (hartSupports Ext_Zfinx))) "extensions/FD/fdext_regs.sail:225.59-225.60" : SailM Unit)
  (pure (nan_unbox (m := 16) (← (rF_bits i))))

def wF_H (i : fregidx) (data : (BitVec 16)) : SailM Unit := do
  (PreSail.assert (flen ≥b 16) "extensions/FD/fdext_regs.sail:231.19-231.20" : SailM Unit)
  (PreSail.assert ((hartSupports Ext_F) && (not (hartSupports Ext_Zfinx))) "extensions/FD/fdext_regs.sail:232.59-232.60" : SailM Unit)
  (wF_bits i (nan_box (n := (4 *i 8)) data))

def rF_S (i : fregidx) : SailM (BitVec 32) := do
  (PreSail.assert (flen ≥b 32) "extensions/FD/fdext_regs.sail:238.19-238.20" : SailM Unit)
  (PreSail.assert ((hartSupports Ext_F) && (not (hartSupports Ext_Zfinx))) "extensions/FD/fdext_regs.sail:239.59-239.60" : SailM Unit)
  (pure (nan_unbox (m := 32) (← (rF_bits i))))

def wF_S (i : fregidx) (data : (BitVec 32)) : SailM Unit := do
  (PreSail.assert (flen ≥b 32) "extensions/FD/fdext_regs.sail:245.19-245.20" : SailM Unit)
  (PreSail.assert ((hartSupports Ext_F) && (not (hartSupports Ext_Zfinx))) "extensions/FD/fdext_regs.sail:246.59-246.60" : SailM Unit)
  (wF_bits i (nan_box (n := (4 *i 8)) data))

def rF_D (i : fregidx) : SailM (BitVec 64) := do
  (PreSail.assert (flen ≥b 64) "extensions/FD/fdext_regs.sail:252.19-252.20" : SailM Unit)
  throw Error.Exit

def wF_D (i : fregidx) (data : (BitVec 64)) : SailM Unit := do
  (PreSail.assert (flen ≥b 64) "extensions/FD/fdext_regs.sail:259.19-259.20" : SailM Unit)
  throw Error.Exit

def rF_or_X_H (i : fregidx) : SailM (BitVec 16) := do
  (PreSail.assert (flen ≥b 16) "extensions/FD/fdext_regs.sail:271.19-271.20" : SailM Unit)
  (PreSail.assert (neq_bool (hartSupports Ext_F) (hartSupports Ext_Zfinx)) "extensions/FD/fdext_regs.sail:272.55-272.56" : SailM Unit)
  if ((hartSupports Ext_F) : Bool)
  then (rF_H i)
  else (pure (Sail.BitVec.extractLsb (← (rX_bits (fregidx_to_regidx i))) 15 0))

def rF_or_X_S (i : fregidx) : SailM (BitVec 32) := do
  (PreSail.assert (flen ≥b 32) "extensions/FD/fdext_regs.sail:280.19-280.20" : SailM Unit)
  (PreSail.assert (neq_bool (hartSupports Ext_F) (hartSupports Ext_Zfinx)) "extensions/FD/fdext_regs.sail:281.55-281.56" : SailM Unit)
  if ((hartSupports Ext_F) : Bool)
  then (rF_S i)
  else (pure (Sail.BitVec.extractLsb (← (rX_bits (fregidx_to_regidx i))) 31 0))

def rF_or_X_D (i : fregidx) : SailM (BitVec 64) := do
  (PreSail.assert (flen ≥b 64) "extensions/FD/fdext_regs.sail:289.19-289.20" : SailM Unit)
  throw Error.Exit

def wF_or_X_H (i : fregidx) (data : (BitVec 16)) : SailM Unit := do
  (PreSail.assert (flen ≥b 16) "extensions/FD/fdext_regs.sail:304.19-304.20" : SailM Unit)
  (PreSail.assert (neq_bool (hartSupports Ext_F) (hartSupports Ext_Zfinx)) "extensions/FD/fdext_regs.sail:305.55-305.56" : SailM Unit)
  if ((hartSupports Ext_F) : Bool)
  then (wF_H i data)
  else (wX_bits (fregidx_to_regidx i) (sign_extend (m := 64) data))

def wF_or_X_S (i : fregidx) (data : (BitVec 32)) : SailM Unit := do
  (PreSail.assert (flen ≥b 32) "extensions/FD/fdext_regs.sail:313.19-313.20" : SailM Unit)
  (PreSail.assert (neq_bool (hartSupports Ext_F) (hartSupports Ext_Zfinx)) "extensions/FD/fdext_regs.sail:314.55-314.56" : SailM Unit)
  if ((hartSupports Ext_F) : Bool)
  then (wF_S i data)
  else (wX_bits (fregidx_to_regidx i) (sign_extend (m := 64) data))

def wF_or_X_D (i : fregidx) (data : (BitVec 64)) : SailM Unit := do
  (PreSail.assert (flen ≥b 64) "extensions/FD/fdext_regs.sail:322.20-322.21" : SailM Unit)
  throw Error.Exit

def freg_abi_name_raw_forwards (arg_ : (BitVec 5)) : String :=
  match arg_ with
  | 0b00000 => "ft0"
  | 0b00001 => "ft1"
  | 0b00010 => "ft2"
  | 0b00011 => "ft3"
  | 0b00100 => "ft4"
  | 0b00101 => "ft5"
  | 0b00110 => "ft6"
  | 0b00111 => "ft7"
  | 0b01000 => "fs0"
  | 0b01001 => "fs1"
  | 0b01010 => "fa0"
  | 0b01011 => "fa1"
  | 0b01100 => "fa2"
  | 0b01101 => "fa3"
  | 0b01110 => "fa4"
  | 0b01111 => "fa5"
  | 0b10000 => "fa6"
  | 0b10001 => "fa7"
  | 0b10010 => "fs2"
  | 0b10011 => "fs3"
  | 0b10100 => "fs4"
  | 0b10101 => "fs5"
  | 0b10110 => "fs6"
  | 0b10111 => "fs7"
  | 0b11000 => "fs8"
  | 0b11001 => "fs9"
  | 0b11010 => "fs10"
  | 0b11011 => "fs11"
  | 0b11100 => "ft8"
  | 0b11101 => "ft9"
  | 0b11110 => "ft10"
  | _ => "ft11"

def freg_abi_name_raw_backwards (arg_ : String) : SailM (BitVec 5) := do
  match arg_ with
  | "ft0" => (pure 0b00000#5)
  | "ft1" => (pure 0b00001#5)
  | "ft2" => (pure 0b00010#5)
  | "ft3" => (pure 0b00011#5)
  | "ft4" => (pure 0b00100#5)
  | "ft5" => (pure 0b00101#5)
  | "ft6" => (pure 0b00110#5)
  | "ft7" => (pure 0b00111#5)
  | "fs0" => (pure 0b01000#5)
  | "fs1" => (pure 0b01001#5)
  | "fa0" => (pure 0b01010#5)
  | "fa1" => (pure 0b01011#5)
  | "fa2" => (pure 0b01100#5)
  | "fa3" => (pure 0b01101#5)
  | "fa4" => (pure 0b01110#5)
  | "fa5" => (pure 0b01111#5)
  | "fa6" => (pure 0b10000#5)
  | "fa7" => (pure 0b10001#5)
  | "fs2" => (pure 0b10010#5)
  | "fs3" => (pure 0b10011#5)
  | "fs4" => (pure 0b10100#5)
  | "fs5" => (pure 0b10101#5)
  | "fs6" => (pure 0b10110#5)
  | "fs7" => (pure 0b10111#5)
  | "fs8" => (pure 0b11000#5)
  | "fs9" => (pure 0b11001#5)
  | "fs10" => (pure 0b11010#5)
  | "fs11" => (pure 0b11011#5)
  | "ft8" => (pure 0b11100#5)
  | "ft9" => (pure 0b11101#5)
  | "ft10" => (pure 0b11110#5)
  | "ft11" => (pure 0b11111#5)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def freg_abi_name_raw_forwards_matches (arg_ : (BitVec 5)) : Bool :=
  match arg_ with
  | 0b00000 => true
  | 0b00001 => true
  | 0b00010 => true
  | 0b00011 => true
  | 0b00100 => true
  | 0b00101 => true
  | 0b00110 => true
  | 0b00111 => true
  | 0b01000 => true
  | 0b01001 => true
  | 0b01010 => true
  | 0b01011 => true
  | 0b01100 => true
  | 0b01101 => true
  | 0b01110 => true
  | 0b01111 => true
  | 0b10000 => true
  | 0b10001 => true
  | 0b10010 => true
  | 0b10011 => true
  | 0b10100 => true
  | 0b10101 => true
  | 0b10110 => true
  | 0b10111 => true
  | 0b11000 => true
  | 0b11001 => true
  | 0b11010 => true
  | 0b11011 => true
  | 0b11100 => true
  | 0b11101 => true
  | 0b11110 => true
  | 0b11111 => true
  | _ => false

def freg_abi_name_raw_backwards_matches (arg_ : String) : Bool :=
  match arg_ with
  | "ft0" => true
  | "ft1" => true
  | "ft2" => true
  | "ft3" => true
  | "ft4" => true
  | "ft5" => true
  | "ft6" => true
  | "ft7" => true
  | "fs0" => true
  | "fs1" => true
  | "fa0" => true
  | "fa1" => true
  | "fa2" => true
  | "fa3" => true
  | "fa4" => true
  | "fa5" => true
  | "fa6" => true
  | "fa7" => true
  | "fs2" => true
  | "fs3" => true
  | "fs4" => true
  | "fs5" => true
  | "fs6" => true
  | "fs7" => true
  | "fs8" => true
  | "fs9" => true
  | "fs10" => true
  | "fs11" => true
  | "ft8" => true
  | "ft9" => true
  | "ft10" => true
  | "ft11" => true
  | _ => false

def freg_arch_name_raw_forwards (arg_ : (BitVec 5)) : String :=
  match arg_ with
  | 0b00000 => "f0"
  | 0b00001 => "f1"
  | 0b00010 => "f2"
  | 0b00011 => "f3"
  | 0b00100 => "f4"
  | 0b00101 => "f5"
  | 0b00110 => "f6"
  | 0b00111 => "f7"
  | 0b01000 => "f8"
  | 0b01001 => "f9"
  | 0b01010 => "f10"
  | 0b01011 => "f11"
  | 0b01100 => "f12"
  | 0b01101 => "f13"
  | 0b01110 => "f14"
  | 0b01111 => "f15"
  | 0b10000 => "f16"
  | 0b10001 => "f17"
  | 0b10010 => "f18"
  | 0b10011 => "f19"
  | 0b10100 => "f20"
  | 0b10101 => "f21"
  | 0b10110 => "f22"
  | 0b10111 => "f23"
  | 0b11000 => "f24"
  | 0b11001 => "f25"
  | 0b11010 => "f26"
  | 0b11011 => "f27"
  | 0b11100 => "f28"
  | 0b11101 => "f29"
  | 0b11110 => "f30"
  | _ => "f31"

def freg_arch_name_raw_backwards (arg_ : String) : SailM (BitVec 5) := do
  match arg_ with
  | "f0" => (pure 0b00000#5)
  | "f1" => (pure 0b00001#5)
  | "f2" => (pure 0b00010#5)
  | "f3" => (pure 0b00011#5)
  | "f4" => (pure 0b00100#5)
  | "f5" => (pure 0b00101#5)
  | "f6" => (pure 0b00110#5)
  | "f7" => (pure 0b00111#5)
  | "f8" => (pure 0b01000#5)
  | "f9" => (pure 0b01001#5)
  | "f10" => (pure 0b01010#5)
  | "f11" => (pure 0b01011#5)
  | "f12" => (pure 0b01100#5)
  | "f13" => (pure 0b01101#5)
  | "f14" => (pure 0b01110#5)
  | "f15" => (pure 0b01111#5)
  | "f16" => (pure 0b10000#5)
  | "f17" => (pure 0b10001#5)
  | "f18" => (pure 0b10010#5)
  | "f19" => (pure 0b10011#5)
  | "f20" => (pure 0b10100#5)
  | "f21" => (pure 0b10101#5)
  | "f22" => (pure 0b10110#5)
  | "f23" => (pure 0b10111#5)
  | "f24" => (pure 0b11000#5)
  | "f25" => (pure 0b11001#5)
  | "f26" => (pure 0b11010#5)
  | "f27" => (pure 0b11011#5)
  | "f28" => (pure 0b11100#5)
  | "f29" => (pure 0b11101#5)
  | "f30" => (pure 0b11110#5)
  | "f31" => (pure 0b11111#5)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def freg_arch_name_raw_forwards_matches (arg_ : (BitVec 5)) : Bool :=
  match arg_ with
  | 0b00000 => true
  | 0b00001 => true
  | 0b00010 => true
  | 0b00011 => true
  | 0b00100 => true
  | 0b00101 => true
  | 0b00110 => true
  | 0b00111 => true
  | 0b01000 => true
  | 0b01001 => true
  | 0b01010 => true
  | 0b01011 => true
  | 0b01100 => true
  | 0b01101 => true
  | 0b01110 => true
  | 0b01111 => true
  | 0b10000 => true
  | 0b10001 => true
  | 0b10010 => true
  | 0b10011 => true
  | 0b10100 => true
  | 0b10101 => true
  | 0b10110 => true
  | 0b10111 => true
  | 0b11000 => true
  | 0b11001 => true
  | 0b11010 => true
  | 0b11011 => true
  | 0b11100 => true
  | 0b11101 => true
  | 0b11110 => true
  | 0b11111 => true
  | _ => false

def freg_arch_name_raw_backwards_matches (arg_ : String) : Bool :=
  match arg_ with
  | "f0" => true
  | "f1" => true
  | "f2" => true
  | "f3" => true
  | "f4" => true
  | "f5" => true
  | "f6" => true
  | "f7" => true
  | "f8" => true
  | "f9" => true
  | "f10" => true
  | "f11" => true
  | "f12" => true
  | "f13" => true
  | "f14" => true
  | "f15" => true
  | "f16" => true
  | "f17" => true
  | "f18" => true
  | "f19" => true
  | "f20" => true
  | "f21" => true
  | "f22" => true
  | "f23" => true
  | "f24" => true
  | "f25" => true
  | "f26" => true
  | "f27" => true
  | "f28" => true
  | "f29" => true
  | "f30" => true
  | "f31" => true
  | _ => false

def freg_name_forwards (arg_ : fregidx) : SailM String := do
  match arg_ with
  | .Fregidx i =>
    (do
      if ((get_config_use_abi_names ()) : Bool)
      then (pure (freg_abi_name_raw_forwards i))
      else
        (do
          if ((not (get_config_use_abi_names ())) : Bool)
          then (pure (freg_arch_name_raw_forwards i))
          else
            (do
              (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
              throw Error.Exit)))

def freg_name_backwards (arg_ : String) : SailM fregidx := do
  let head_exp_ := arg_
  match (← do
    let mapping0_ := head_exp_
    if ((freg_abi_name_raw_backwards_matches mapping0_) : Bool)
    then
      (do
        match (← (freg_abi_name_raw_backwards mapping0_)) with
        | i => (pure (some (Fregidx i))))
    else (pure none)) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let mapping1_ := head_exp_
        if ((freg_arch_name_raw_backwards_matches mapping1_) : Bool)
        then
          (do
            match (← (freg_arch_name_raw_backwards mapping1_)) with
            | i => (pure (some (Fregidx i))))
        else (pure none)) with
      | .some result => (pure result)
      | _ =>
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))

def freg_name_forwards_matches (arg_ : fregidx) : Bool :=
  match arg_ with
  | .Fregidx i =>
    (if ((get_config_use_abi_names ()) : Bool)
    then true
    else
      (if ((not (get_config_use_abi_names ())) : Bool)
      then true
      else false))

def freg_name_backwards_matches (arg_ : String) : SailM Bool := do
  let head_exp_ := arg_
  match (← do
    let mapping0_ := head_exp_
    if ((freg_abi_name_raw_backwards_matches mapping0_) : Bool)
    then
      (do
        match (← (freg_abi_name_raw_backwards mapping0_)) with
        | i => (pure (some true)))
    else (pure none)) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let mapping1_ := head_exp_
        if ((freg_arch_name_raw_backwards_matches mapping1_) : Bool)
        then
          (do
            match (← (freg_arch_name_raw_backwards mapping1_)) with
            | i => (pure (some true)))
        else (pure none)) with
      | .some result => (pure result)
      | none =>
        (match head_exp_ with
        | _ => (pure false)))

def freg_or_reg_name_forwards (arg_ : fregidx) : SailM String := do
  let f := arg_
  if ((hartSupports Ext_Zfinx) : Bool)
  then (reg_name_forwards (fregidx_to_regidx f))
  else (freg_name_forwards f)

def freg_or_reg_name_backwards (arg_ : String) : SailM fregidx := do
  let head_exp_ := arg_
  match (← do
    let mapping0_ := head_exp_
    if ((← (reg_name_backwards_matches mapping0_)) : Bool)
    then
      (do
        match (← (reg_name_backwards mapping0_)) with
        | .Regidx i =>
          (if ((hartSupports Ext_Zfinx) : Bool)
          then (pure (some (Fregidx (zero_extend (m := 5) i))))
          else (pure none)))
    else (pure none)) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let mapping1_ := head_exp_
        if ((← (freg_name_backwards_matches mapping1_)) : Bool)
        then
          (do
            match (← (freg_name_backwards mapping1_)) with
            | f => (pure (some f)))
        else (pure none)) with
      | .some result => (pure result)
      | _ =>
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))

def freg_or_reg_name_forwards_matches (arg_ : fregidx) : Bool :=
  let f := arg_
  if ((hartSupports Ext_Zfinx) : Bool)
  then true
  else true

def freg_or_reg_name_backwards_matches (arg_ : String) : SailM Bool := do
  let head_exp_ := arg_
  match (← do
    let mapping0_ := head_exp_
    if ((← (reg_name_backwards_matches mapping0_)) : Bool)
    then
      (do
        match (← (reg_name_backwards mapping0_)) with
        | .Regidx i =>
          (if ((hartSupports Ext_Zfinx) : Bool)
          then (pure (some true))
          else (pure none)))
    else (pure none)) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let mapping1_ := head_exp_
        if ((← (freg_name_backwards_matches mapping1_)) : Bool)
        then
          (do
            match (← (freg_name_backwards mapping1_)) with
            | f => (pure (some true)))
        else (pure none)) with
      | .some result => (pure result)
      | none =>
        (match head_exp_ with
        | _ => (pure false)))

def cfreg_name_forwards (arg_ : cfregidx) : SailM String := do
  match arg_ with
  | .Cfregidx i => (freg_name_forwards (Fregidx (0b01#2 +++ (i : (BitVec 3)))))

def cfreg_name_backwards (arg_ : String) : SailM cfregidx := do
  let head_exp_ := arg_
  match (← do
    let mapping0_ := head_exp_
    if ((← (freg_name_backwards_matches mapping0_)) : Bool)
    then
      (do
        match (← (freg_name_backwards mapping0_)) with
        | .Fregidx v__4 =>
          (if (((Sail.BitVec.extractLsb v__4 4 3) == (0b01#2 : (BitVec 2))) : Bool)
          then
            (let i : (BitVec 3) := (Sail.BitVec.extractLsb v__4 2 0)
            (pure (some (Cfregidx i))))
          else (pure none)))
    else (pure none)) with
  | .some result => (pure result)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def cfreg_name_forwards_matches (arg_ : cfregidx) : Bool :=
  match arg_ with
  | .Cfregidx i => true

def cfreg_name_backwards_matches (arg_ : String) : SailM Bool := do
  let head_exp_ := arg_
  match (← do
    let mapping0_ := head_exp_
    if ((← (freg_name_backwards_matches mapping0_)) : Bool)
    then
      (do
        match (← (freg_name_backwards mapping0_)) with
        | .Fregidx v__6 =>
          (if (((Sail.BitVec.extractLsb v__6 4 3) == (0b01#2 : (BitVec 2))) : Bool)
          then (pure (some true))
          else (pure none)))
    else (pure none)) with
  | .some result => (pure result)
  | none =>
    (match head_exp_ with
    | _ => (pure false))

def undefined_Fcsr (_ : Unit) : SailM (BitVec 32) := do
  (undefined_bitvector 32)

def Mk_Fcsr (v : (BitVec 32)) : (BitVec 32) :=
  v

def _get_Fcsr_FFLAGS (v : (BitVec 32)) : (BitVec 5) :=
  (Sail.BitVec.extractLsb v 4 0)

def _update_Fcsr_FFLAGS (v : (BitVec 32)) (x : (BitVec 5)) : (BitVec 32) :=
  (Sail.BitVec.updateSubrange v 4 0 x)

def _set_Fcsr_FFLAGS (r_ref : (RegisterRef (BitVec 32))) (v : (BitVec 5)) : SailM Unit := do
  let r ← do (reg_deref r_ref)
  writeRegRef r_ref (_update_Fcsr_FFLAGS r v)

def _get_Fcsr_FRM (v : (BitVec 32)) : (BitVec 3) :=
  (Sail.BitVec.extractLsb v 7 5)

def _update_Fcsr_FRM (v : (BitVec 32)) (x : (BitVec 3)) : (BitVec 32) :=
  (Sail.BitVec.updateSubrange v 7 5 x)

def _set_Fcsr_FRM (r_ref : (RegisterRef (BitVec 32))) (v : (BitVec 3)) : SailM Unit := do
  let r ← do (reg_deref r_ref)
  writeRegRef r_ref (_update_Fcsr_FRM r v)

def write_fcsr (frm : (BitVec 3)) (fflags : (BitVec 5)) : SailM Unit := do
  writeReg fcsr (Sail.BitVec.updateSubrange (← readReg fcsr) 7 5 frm)
  writeReg fcsr (Sail.BitVec.updateSubrange (← readReg fcsr) 4 0 fflags)
  (dirty_fd_context_if_present ())

def accrue_fflags (flags : (BitVec 5)) : SailM Unit := do
  let f ← do (pure ((_get_Fcsr_FFLAGS (← readReg fcsr)) ||| flags))
  if (((_get_Fcsr_FFLAGS (← readReg fcsr)) != f) : Bool)
  then
    (do
      writeReg fcsr (Sail.BitVec.updateSubrange (← readReg fcsr) 4 0 f)
      (dirty_fd_context_if_present ()))
  else (pure ())

