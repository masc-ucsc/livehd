/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `RV32_Arch_Model`: extensions, CSR legalization, CSR access

Mirrors Sail's `hartSupports` and `currentlyEnabled` (`Extensions.lean`, `Types.lean`), the
`legalize_*` functions (`SysRegs.lean`), `is_CSR_accessible` and `check_CSR` (`SysControl.lean`),
and `read_CSR` and `write_CSR` (`ZicsrInsts.lean`).

`read_CSR` and `write_CSR` cover the CSRs that `is_CSR_accessible` admits in this configuration
(`doCSR` calls them only after `check_CSR`): misa, mstatus, mstatush, mie, mip, mcause, mtval,
mscratch, mcountinhibit, the machine information CSRs, tselect, mtvec, mepc, and the counters
(cycle, time, instret and their high halves; mcycle, minstret and theirs). Any other number gives
0 and no change; Sail never reaches those cases either.
-/
import LIFTRV32Sail.RV32_Arch_Model.Machine

namespace LIFTRV32Sail.RV32_Arch_Model

open LIFTRV

/-! ## Extensions -/

/-- The extensions `RV32_Arch_Model` asks about: the part of Sail's `extension` its functions query. -/
inductive Ext where
  | Ext_M | Ext_C | Ext_Zca | Ext_Zmmul | Ext_U | Ext_S | Ext_F | Ext_D | Ext_V | Ext_Zfinx
  | Ext_Zicsr | Ext_Zicntr | Ext_Zifencei | Ext_Sstc | Ext_Smcntrpmf | Ext_Zicfilp | Ext_Zkr
  | Ext_Sv32
  deriving Repr, DecidableEq

/-- Sail's `hartSupports`: the configuration's `extensions` (`rv32imc_lift.json`). For `Ext_C`
Sail computes `hartSupports Zca && (hartSupports Zcf || !hartSupports F || xlen != 32) &&
(hartSupports Zcd || !hartSupports D)`, which is true here. -/
def hartSupports : Ext → Bool
  | .Ext_M => true
  | .Ext_C => true
  | .Ext_Zca => true
  | .Ext_Zicsr => true
  | .Ext_Zicntr => true
  | .Ext_Zifencei => true
  | .Ext_Zmmul | .Ext_U | .Ext_S | .Ext_F | .Ext_D | .Ext_V | .Ext_Zfinx | .Ext_Sstc
  | .Ext_Smcntrpmf | .Ext_Zicfilp | .Ext_Zkr | .Ext_Sv32 => false

/-- Sail's `get_xLPE`: false for every privilege here (`mseccfg.MLPE`, `menvcfg.LPE` and
`senvcfg.LPE` are 0). -/
def get_xLPE (_p : Priv) : Bool := false

/-- Sail's `flen` (F and D are off). -/
def flen : Nat := 32

/-- Sail's `currentlyEnabled`. Sail's clauses call `currentlyEnabled` on other extensions (a
recursion with a termination measure); here each such call is written out in place, so the
function is not recursive. `Ext_Zkr` is false by the `lift_ext_off` module
(`Sail/intake/patches/sail-riscv/0001-lift-modules.patch`). -/
def currentlyEnabled (m : Machine) : Ext → Bool
  | .Ext_Zicsr => hartSupports .Ext_Zicsr
  | .Ext_Zicntr => hartSupports .Ext_Zicntr && hartSupports .Ext_Zicsr
  | .Ext_Zifencei => hartSupports .Ext_Zifencei
  | .Ext_U => hartSupports .Ext_U && (_get_Misa_U m.csr.misa == 1#1 && hartSupports .Ext_Zicsr)
  | .Ext_S => hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr)
  | .Ext_Sv32 => hartSupports .Ext_Sv32 &&
      (hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr))
  | .Ext_F => hartSupports .Ext_F && (_get_Misa_F m.csr.misa == 1#1 &&
      (_get_Mstatus_FS m.csr.mstatus != 0b00#2 && hartSupports .Ext_Zicsr))
  | .Ext_D => hartSupports .Ext_D && (_get_Misa_D m.csr.misa == 1#1 &&
      (_get_Mstatus_FS m.csr.mstatus != 0b00#2 && (decide (flen ≥ 64) && hartSupports .Ext_Zicsr)))
  | .Ext_Zfinx => hartSupports .Ext_Zfinx && hartSupports .Ext_Zicsr
  | .Ext_V => hartSupports .Ext_V && (_get_Misa_V m.csr.misa == 1#1 &&
      (_get_Mstatus_VS m.csr.mstatus != 0b00#2 && hartSupports .Ext_Zicsr))
  | .Ext_Smcntrpmf => hartSupports .Ext_Smcntrpmf && (hartSupports .Ext_Zicntr && hartSupports .Ext_Zicsr)
  | .Ext_Zicfilp => hartSupports .Ext_Zicsr && (hartSupports .Ext_Zicfilp && get_xLPE m.priv)
  | .Ext_Sstc => hartSupports .Ext_Sstc
  | .Ext_C => hartSupports .Ext_C && _get_Misa_C m.csr.misa == 1#1
  | .Ext_Zca => hartSupports .Ext_Zca &&
      ((hartSupports .Ext_C && _get_Misa_C m.csr.misa == 1#1) || !hartSupports .Ext_C)
  | .Ext_M => hartSupports .Ext_M && _get_Misa_M m.csr.misa == 1#1
  | .Ext_Zmmul => hartSupports .Ext_Zmmul || (hartSupports .Ext_M && _get_Misa_M m.csr.misa == 1#1)
  | .Ext_Zkr => false

/-- Sail's `virtual_memory_supported`. Sv39, Sv48 and Sv57 are RV64 modes (`hartSupports` is
false for them), so only Sv32 is asked. -/
def virtual_memory_supported (m : Machine) : Bool := currentlyEnabled m .Ext_Sv32

/-- Sail's `have_nominal_privLevel`. -/
def have_nominal_privLevel (m : Machine) (priv : BitVec 2) : Bool :=
  if priv = 0b00#2 then currentlyEnabled m .Ext_U
  else if priv = 0b01#2 then currentlyEnabled m .Ext_S
  else if priv = 0b10#2 then false
  else true

/-- Sail's `lowest_supported_privLevel`. -/
def lowest_supported_privLevel (m : Machine) : Priv :=
  if currentlyEnabled m .Ext_U then .user else .machine

/-! ## Legalization (Sail's `legalize_*`) -/

/-- Sail's `ext_veto_disable_C`. -/
def ext_veto_disable_C : Bool := false

/-- Sail's `legalize_misa`. It reads `nextPC`: C cannot be turned off when the next instruction
is not 4-byte aligned. -/
def legalize_misa (s : Machine) (m v : BitVec 32) : BitVec 32 :=
  if (!sys_enable_writable_misa) ||
      (_get_Misa_C v == 0#1 && (access s.nextPC 1 == 1#1 || ext_veto_disable_C)) then m
  else
    _update_Misa_V
      (_update_Misa_U
        (_update_Misa_S
          (_update_Misa_M
            (_update_Misa_E
              (_update_Misa_I
                (_update_Misa_H
                  (_update_Misa_F
                    (_update_Misa_D
                      (_update_Misa_C
                        (_update_Misa_B
                          (_update_Misa_A m 0#1)   -- hartSupports Ext_A = false
                          0#1)                     -- hartSupports Ext_B = false
                        (if hartSupports .Ext_C then _get_Misa_C v else 0#1))
                      (if hartSupports .Ext_D && _get_Misa_F v == 1#1 then _get_Misa_D v else 0#1))
                    (if hartSupports .Ext_F then _get_Misa_F v else 0#1))
                  0#1)                             -- hartSupports Ext_H = false
                (bool_to_bits true))         -- I := !base_E_enabled
              (bool_to_bits false))          -- E := base_E_enabled
            (if hartSupports .Ext_M then _get_Misa_M v else 0#1))
          (if hartSupports .Ext_S && _get_Misa_U v == 1#1 then _get_Misa_S v else 0#1))
        (if hartSupports .Ext_U then _get_Misa_U v else 0#1))
      (if hartSupports .Ext_V && (_get_Misa_F v == 1#1 && _get_Misa_D v == 1#1) then _get_Misa_V v
       else 0#1)

/-- Sail's `legalize_mstatus`. `extStatus_to_bits Off` is 0b00; a field is `Dirty` when it is
0b11. -/
def legalize_mstatus (s : Machine) (o v : BitVec 64) : BitVec 64 :=
  let o :=
    _update_Mstatus_SIE
      (_update_Mstatus_MIE
        (_update_Mstatus_SPIE
          (_update_Mstatus_MPIE
            (_update_Mstatus_VS
              (_update_Mstatus_SPP
                (_update_Mstatus_MPP
                  (_update_Mstatus_FS
                    (_update_Mstatus_XS
                      (_update_Mstatus_MPRV
                        (_update_Mstatus_SUM
                          (_update_Mstatus_MXR
                            (_update_Mstatus_TVM
                              (_update_Mstatus_TW
                                (_update_Mstatus_TSR
                                  (_update_Mstatus_SPELP
                                    (_update_Mstatus_MPELP o
                                      (if hartSupports .Ext_Zicfilp then _get_Mstatus_MPELP v else 0#1))
                                    (if hartSupports .Ext_Zicfilp then _get_Mstatus_SPELP v else 0#1))
                                  (if currentlyEnabled s .Ext_S then _get_Mstatus_TSR v else 0#1))
                                (if currentlyEnabled s .Ext_U then _get_Mstatus_TW v else 0#1))
                              (if currentlyEnabled s .Ext_S then _get_Mstatus_TVM v else 0#1))
                            (if currentlyEnabled s .Ext_S then _get_Mstatus_MXR v else 0#1))
                          (if virtual_memory_supported s then _get_Mstatus_SUM v else 0#1))
                        (if currentlyEnabled s .Ext_U then _get_Mstatus_MPRV v else 0#1))
                      0b00#2)
                    (if hartSupports .Ext_Zfinx then 0b00#2 else _get_Mstatus_FS v))
                  (if have_nominal_privLevel s (_get_Mstatus_MPP v) then _get_Mstatus_MPP v
                   else privLevel_to_bits (lowest_supported_privLevel s)))
                (if currentlyEnabled s .Ext_S then _get_Mstatus_SPP v else 0#1))
              (if hartSupports .Ext_V then _get_Mstatus_VS v else 0b00#2))
            (_get_Mstatus_MPIE v))
          (if currentlyEnabled s .Ext_S then _get_Mstatus_SPIE v else 0#1))
        (_get_Mstatus_MIE v))
      (if currentlyEnabled s .Ext_S then _get_Mstatus_SIE v else 0#1)
  let dirty := _get_Mstatus_FS o == 0b11#2 || (_get_Mstatus_XS o == 0b11#2 || _get_Mstatus_VS o == 0b11#2)
  _update_Mstatus_SD o (bool_to_bits dirty)

/-- Sail's `legalize_mip`. `menvcfg.STCE` is 0 here. -/
def legalize_mip (s : Machine) (o v : BitVec 32) : BitVec 32 :=
  _update_Minterrupts_STI
    (_update_Minterrupts_SSI
      (_update_Minterrupts_SEI o
        (if currentlyEnabled s .Ext_S then _get_Minterrupts_SEI v else 0#1))
      (if currentlyEnabled s .Ext_S then _get_Minterrupts_SSI v else 0#1))
    (if currentlyEnabled s .Ext_S then
       (if currentlyEnabled s .Ext_Sstc && false then _get_Minterrupts_STI o else _get_Minterrupts_STI v)
     else 0#1)

/-- Sail's `legalize_mie`. -/
def legalize_mie (s : Machine) (o v : BitVec 32) : BitVec 32 :=
  _update_Minterrupts_SSI
    (_update_Minterrupts_STI
      (_update_Minterrupts_SEI
        (_update_Minterrupts_MSI
          (_update_Minterrupts_MTI (_update_Minterrupts_MEI o (_get_Minterrupts_MEI v))
            (_get_Minterrupts_MTI v)) (_get_Minterrupts_MSI v))
        (if currentlyEnabled s .Ext_S then _get_Minterrupts_SEI v else 0#1))
      (if currentlyEnabled s .Ext_S then _get_Minterrupts_STI v else 0#1))
    (if currentlyEnabled s .Ext_S then _get_Minterrupts_SSI v else 0#1)

/-- Sail's `legalize_tvec`: a reserved mode keeps the old mode. -/
def legalize_tvec (o v : BitVec 32) : BitVec 32 :=
  match trapVectorMode_of_bits (_get_Mtvec_Mode v) with
  | .TV_Direct => v
  | .TV_Vector => v
  | .TV_Reserved => _update_Mtvec_Mode v (_get_Mtvec_Mode o)

/-- Sail's `legalize_mcountinhibit`: CY and IR (and the HPM bits) are writable, TM is not. -/
def legalize_mcountinhibit (_c v : BitVec 32) : BitVec 32 :=
  v &&& (sys_writable_hpm_counters.extractLsb 31 3 ++ 0b101#3)

/-- Sail's `legalize_xepc`. `hartSupports Ext_Zca` is true, so only bit 0 is cleared. -/
def legalize_xepc (v : BitVec 32) : BitVec 32 :=
  if hartSupports .Ext_Zca then updateSubrange v 0 0 0#1 else updateSubrange v 1 0 0b00#2

/-- Sail's `align_pc`: bit 0 cleared, and bit 1 too when C is off. -/
def align_pc (m : Machine) (addr : BitVec 32) : BitVec 32 :=
  if currentlyEnabled m .Ext_Zca then updateSubrange addr 0 0 0#1 else updateSubrange addr 1 0 0b00#2

/-- Sail's `get_xepc`. Only `Machine` is reached here (`SRET` is illegal before it reads `sepc`);
the other privileges give `mepc` too. -/
def get_xepc (m : Machine) (_p : Priv) : BitVec 32 := align_pc m m.csr.mepc

/-- Sail's `set_xepc` for `Machine` (the only privilege that reaches it here). -/
def set_xepc (m : Machine) (_p : Priv) (value : BitVec 32) : BitVec 32 × Machine :=
  let target := legalize_xepc value
  (target, m.setCsr { m.csr with mepc := target })

/-- Sail's `get_mtvec`. -/
def get_mtvec (m : Machine) : BitVec 32 := m.csr.mtvec

/-- Sail's `set_mtvec`. -/
def set_mtvec (m : Machine) (value : BitVec 32) : BitVec 32 × Machine :=
  let m := m.setCsr { m.csr with mtvec := legalize_tvec m.csr.mtvec value }
  (m.csr.mtvec, m)

/-- Sail's `tvec_addr`. -/
def tvec_addr (m c : BitVec 32) : Option (BitVec 32) :=
  let base : BitVec 32 := _get_Mtvec_Base m ++ 0b00#2
  match trapVectorMode_of_bits (_get_Mtvec_Mode m) with
  | .TV_Direct => some base
  | .TV_Vector =>
    if _get_Mcause_IsInterrupt c == 1#1 then some (base + ((_get_Mcause_Cause c).zeroExtend 32 <<< 2))
    else some base
  | .TV_Reserved => none

/-! ## Counters -/

/-- Sail's `feature_enabled_for_priv`. -/
def feature_enabled_for_priv (m : Machine) (p : Priv) (machine_enable_bit supervisor_enable_bit : BitVec 1) :
    Bool :=
  match p with
  | .machine => true
  | .supervisor => machine_enable_bit == 1#1
  | .user => machine_enable_bit == 1#1 && (!currentlyEnabled m .Ext_S || supervisor_enable_bit == 1#1)

/-- Sail's `counter_enabled`. `mcounteren` and `scounteren` are 0 here (their CSRs need U and S). -/
def counter_enabled (m : Machine) (index : Nat) (priv : Priv) : Bool :=
  feature_enabled_for_priv m priv (access (0#32 : BitVec 32) index) (access (0#32 : BitVec 32) index)

/-- Sail's `counter_priv_filter_bit` (Smcntrpmf; its MINH, SINH and UINH bits). -/
def counter_priv_filter_bit (reg : BitVec 64) (priv : Priv) : BitVec 1 :=
  match priv with
  | .machine => reg.extractLsb 62 62
  | .supervisor => reg.extractLsb 61 61
  | .user => reg.extractLsb 60 60

/-- Sail's `should_inc_mcycle`. `mcyclecfg` is 0 here (its CSR needs Smcntrpmf). -/
def should_inc_mcycle (m : Machine) (priv : Priv) : Bool :=
  _get_Counterin_CY m.csr.mcountinhibit == 0#1 && counter_priv_filter_bit 0#64 priv == 0#1

/-- Sail's `should_inc_minstret`. `minstretcfg` is 0 here (its CSR needs Smcntrpmf). -/
def should_inc_minstret (m : Machine) (priv : Priv) : Bool :=
  _get_Counterin_IR m.csr.mcountinhibit == 0#1 && counter_priv_filter_bit 0#64 priv == 0#1

/-! ## CSR access (Sail's `is_CSR_accessible`, `check_CSR`) -/

/-- Sail's `sys_pmp_count`: no PMP entries. -/
def sys_pmp_count : Nat := 0

/-- Sail's `is_CSR_accessible`. `xlen == 32` is true. -/
def is_CSR_accessible (m : Machine) (csr : BitVec 12) (priv : Priv) (_isWrite : Bool) : Bool :=
  match csr with
  | 0x301#12 => true
  | 0x300#12 => true
  | 0x310#12 => true
  | 0x747#12 => currentlyEnabled m .Ext_Zkr || hartSupports .Ext_Zicfilp
  | 0x757#12 => currentlyEnabled m .Ext_Zkr || hartSupports .Ext_Zicfilp
  | 0x30A#12 => currentlyEnabled m .Ext_U
  | 0x31A#12 => currentlyEnabled m .Ext_U
  | 0x10A#12 => currentlyEnabled m .Ext_S
  | 0x304#12 => true
  | 0x344#12 => true
  | 0x302#12 => currentlyEnabled m .Ext_S
  | 0x312#12 => currentlyEnabled m .Ext_S
  | 0x303#12 => currentlyEnabled m .Ext_S
  | 0x342#12 => true
  | 0x343#12 => true
  | 0x340#12 => true
  | 0x106#12 => currentlyEnabled m .Ext_S
  | 0x306#12 => currentlyEnabled m .Ext_U
  | 0x320#12 => true
  | 0xF11#12 => true
  | 0xF12#12 => true
  | 0xF13#12 => true
  | 0xF14#12 => true
  | 0xF15#12 => true
  | 0x100#12 => currentlyEnabled m .Ext_S
  | 0x144#12 => currentlyEnabled m .Ext_S
  | 0x104#12 => currentlyEnabled m .Ext_S
  | 0x140#12 => currentlyEnabled m .Ext_S
  | 0x142#12 => currentlyEnabled m .Ext_S
  | 0x143#12 => currentlyEnabled m .Ext_S
  | 0x7A0#12 => true
  | 0x105#12 => currentlyEnabled m .Ext_S
  | 0x141#12 => currentlyEnabled m .Ext_S
  | 0x305#12 => true
  | 0x341#12 => true
  | v =>
    let hi := v.extractLsb 11 4
    let idx := v.extractLsb 3 0
    if hi == 0x3A#8 then decide (sys_pmp_count > 4 * idx.toNat) && (access idx 0 == 0#1 || true)
    else if hi == 0x3B#8 then decide (sys_pmp_count > (0b00#2 ++ idx).toNat)
    else if hi == 0x3C#8 then decide (sys_pmp_count > (0b01#2 ++ idx).toNat)
    else if hi == 0x3D#8 then decide (sys_pmp_count > (0b10#2 ++ idx).toNat)
    else if hi == 0x3E#8 then decide (sys_pmp_count > (0b11#2 ++ idx).toNat)
    else
      match v with
      | 0x001#12 => currentlyEnabled m .Ext_F || currentlyEnabled m .Ext_Zfinx
      | 0x002#12 => currentlyEnabled m .Ext_F || currentlyEnabled m .Ext_Zfinx
      | 0x003#12 => currentlyEnabled m .Ext_F || currentlyEnabled m .Ext_Zfinx
      | 0x008#12 => currentlyEnabled m .Ext_V
      | 0x009#12 => currentlyEnabled m .Ext_V
      | 0x00A#12 => currentlyEnabled m .Ext_V
      | 0x00F#12 => currentlyEnabled m .Ext_V
      | 0xC20#12 => currentlyEnabled m .Ext_V
      | 0xC21#12 => currentlyEnabled m .Ext_V
      | 0xC22#12 => currentlyEnabled m .Ext_V
      | 0x321#12 => currentlyEnabled m .Ext_Smcntrpmf
      | 0x721#12 => currentlyEnabled m .Ext_Smcntrpmf
      | 0x322#12 => currentlyEnabled m .Ext_Smcntrpmf
      | 0x722#12 => currentlyEnabled m .Ext_Smcntrpmf
      | 0x180#12 => currentlyEnabled m .Ext_S &&
          !(priv == .supervisor && _get_Mstatus_TVM m.csr.mstatus == 1#1)
      | 0xC00#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 0 priv
      | 0xC01#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 1 priv
      | 0xC02#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 2 priv
      | 0xC80#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 0 priv
      | 0xC81#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 1 priv
      | 0xC82#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 2 priv
      | 0xB00#12 => currentlyEnabled m .Ext_Zicntr
      | 0xB02#12 => currentlyEnabled m .Ext_Zicntr
      | 0xB80#12 => currentlyEnabled m .Ext_Zicntr
      | 0xB82#12 => currentlyEnabled m .Ext_Zicntr
      | _ => false

/-- Sail's `csrAccess`: bits 11..10 (0b11 is read-only). -/
def csrAccess (csr : BitVec 12) : BitVec 2 := csr.extractLsb 11 10

/-- Sail's `csrPriv`: bits 9..8, the lowest privilege that may access the CSR. -/
def csrPriv (csr : BitVec 12) : BitVec 2 := csr.extractLsb 9 8

/-- Sail's `check_CSR_priv`. -/
def check_CSR_priv (csr : BitVec 12) (p : Priv) : Bool :=
  (privLevel_to_bits p).toNat ≥ (csrPriv csr).toNat

/-- Sail's `check_CSR_access`. -/
def check_CSR_access (csr : BitVec 12) (isWrite : Bool) : Bool :=
  !(isWrite && csrAccess csr == 0b11#2)

/-- Sail's `check_CSR`. -/
def check_CSR (m : Machine) (csr : BitVec 12) (p : Priv) (isWrite : Bool) : Bool :=
  check_CSR_priv csr p && (check_CSR_access csr isWrite && is_CSR_accessible m csr p isWrite)

/-! ## CSR read and write -/

/-- Sail's `read_CSR`, on the CSRs accessible here. `mvendorid`, `marchid`, `mimpid`, `mhartid`
and `mconfigptr` are 0 (`platform.vendorid`, ...). -/
def read_CSR (m : Machine) (csr : BitVec 12) : BitVec 32 :=
  match csr with
  | 0x301#12 => m.csr.misa
  | 0x300#12 => m.csr.mstatus.extractLsb 31 0
  | 0x310#12 => m.csr.mstatus.extractLsb 63 32
  | 0x304#12 => m.csr.mie
  | 0x344#12 => m.csr.mip
  | 0x342#12 => m.csr.mcause
  | 0x343#12 => m.csr.mtval
  | 0x340#12 => m.csr.mscratch
  | 0x320#12 => m.csr.mcountinhibit
  | 0xF11#12 => 0#32
  | 0xF12#12 => 0#32
  | 0xF13#12 => 0#32
  | 0xF14#12 => 0#32
  | 0xF15#12 => 0#32
  | 0x7A0#12 => ~~~m.csr.tselect
  | 0x305#12 => get_mtvec m
  | 0x341#12 => get_xepc m .machine
  | 0xC00#12 => m.csr.mcycle.extractLsb 31 0
  | 0xC01#12 => m.csr.mtime.extractLsb 31 0
  | 0xC02#12 => m.csr.minstret.extractLsb 31 0
  | 0xC80#12 => m.csr.mcycle.extractLsb 63 32
  | 0xC81#12 => m.csr.mtime.extractLsb 63 32
  | 0xC82#12 => m.csr.minstret.extractLsb 63 32
  | 0xB00#12 => m.csr.mcycle.extractLsb 31 0
  | 0xB02#12 => m.csr.minstret.extractLsb 31 0
  | 0xB80#12 => m.csr.mcycle.extractLsb 63 32
  | 0xB82#12 => m.csr.minstret.extractLsb 63 32
  | _ => 0#32

/-- Sail's `write_CSR`, on the CSRs accessible here: the new machine and Sail's `Ok` value (the
value read back). Every case here is `Ok` in Sail. -/
def write_CSR (m : Machine) (csr : BitVec 12) (value : BitVec 32) : BitVec 32 × Machine :=
  match csr with
  | 0x301#12 =>
    let m := m.setCsr { m.csr with misa := legalize_misa m m.csr.misa value }
    (m.csr.misa, m)
  | 0x300#12 =>
    let m := m.setCsr
      { m.csr with mstatus := legalize_mstatus m m.csr.mstatus (m.csr.mstatus.extractLsb 63 32 ++ value) }
    (m.csr.mstatus.extractLsb 31 0, m)
  | 0x310#12 =>
    let m := m.setCsr
      { m.csr with mstatus := legalize_mstatus m m.csr.mstatus (value ++ m.csr.mstatus.extractLsb 31 0) }
    (m.csr.mstatus.extractLsb 63 32, m)
  | 0x304#12 =>
    let m := m.setCsr { m.csr with mie := legalize_mie m m.csr.mie value }
    (m.csr.mie, m)
  | 0x344#12 =>
    let m := m.setCsr { m.csr with mip := legalize_mip m m.csr.mip value }
    (m.csr.mip, m)
  | 0x342#12 =>
    let m := m.setCsr { m.csr with mcause := value }
    (m.csr.mcause, m)
  | 0x343#12 =>
    let m := m.setCsr { m.csr with mtval := value }
    (m.csr.mtval, m)
  | 0x340#12 =>
    let m := m.setCsr { m.csr with mscratch := value }
    (m.csr.mscratch, m)
  | 0x320#12 =>
    let m := m.setCsr { m.csr with mcountinhibit := legalize_mcountinhibit m.csr.mcountinhibit value }
    (m.csr.mcountinhibit, m)
  | 0x7A0#12 =>
    let m := m.setCsr { m.csr with tselect := value }
    (m.csr.tselect, m)
  | 0x305#12 => set_mtvec m value
  | 0x341#12 => set_xepc m .machine value
  | 0xB00#12 =>
    let m := m.setCsr { m.csr with mcycle := updateSubrange m.csr.mcycle 31 0 value }
    (value, m)
  | 0xB02#12 =>
    let m := m.setCsr { m.csr with minstret := updateSubrange m.csr.minstret 31 0 value }
    let m := { m with minstret_increment := false }
    (value, m)
  | 0xB80#12 =>
    let m := m.setCsr { m.csr with mcycle := updateSubrange m.csr.mcycle 63 32 value }
    (value, m)
  | 0xB82#12 =>
    let m := m.setCsr { m.csr with minstret := updateSubrange m.csr.minstret 63 32 value }
    let m := { m with minstret_increment := false }
    (value, m)
  | _ => (0#32, m)

end LIFTRV32Sail.RV32_Arch_Model
