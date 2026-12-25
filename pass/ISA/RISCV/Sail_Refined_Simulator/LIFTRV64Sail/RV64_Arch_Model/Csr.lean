/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), `RV64_Arch_Model`: extensions, CSR legalization, CSR access

Mirrors Sail's RV64 `hartSupports`, `currentlyEnabled`, the `legalize_*` functions, `is_CSR_accessible`,
`check_CSR`, `read_CSR` and `write_CSR` (`LeanRV64IMAC/{Extensions,Types,SysRegs,SysControl,ZicsrInsts}.lean`),
as route 1's RV32 `RV32_Arch_Model/Csr.lean` does for RV32. The RV64 differences: `mstatus` is one 64-bit CSR
(`mstatush` and the high halves of the counters do not exist: `is_CSR_accessible` is false for them),
`misa`, `mie`, `mip`, `mtvec`, `mepc`, `mcause`, `mtval` are 64 bits, and A is supported (`misa.A`, writable).

`read_CSR` and `write_CSR` cover the CSRs `is_CSR_accessible` admits here (`doCSR` calls them only after
`check_CSR`): misa, mstatus, mie, mip, mcause, mtval, mscratch, mcountinhibit, the machine information CSRs,
tselect, mtvec, mepc, the counters cycle, time, instret, mcycle and minstret, and since stage 2 (S, U, Sv39)
medeleg, mideleg, mcounteren, menvcfg and the supervisor CSRs sstatus, sie, sip, stvec, sscratch, sepc, scause,
stval, satp, scounteren and senvcfg. Any other number gives 0 and no change; Sail never reaches those cases
either.
-/
import LIFTRV64Sail.RV64_Arch_Model.Machine

namespace LIFTRV64Sail.RV64_Arch_Model

open LIFTRV

/-! ## Extensions -/

inductive Ext where
  | Ext_M | Ext_A | Ext_Zaamo | Ext_Zalrsc | Ext_C | Ext_Zca | Ext_Zmmul | Ext_U | Ext_S | Ext_F | Ext_D | Ext_V
  | Ext_Zfinx | Ext_Zicsr | Ext_Zicntr | Ext_Zifencei | Ext_Sstc | Ext_Smcntrpmf | Ext_Zicfilp | Ext_Zkr
  | Ext_Svbare | Ext_Sv32 | Ext_Sv39 | Ext_Sv48 | Ext_Sv57 | Ext_Svnapot | Ext_Svpbmt | Ext_Svrsw60t59b
  | Ext_Zicbom | Ext_Zicboz
  deriving Repr, DecidableEq

/-- Sail's `hartSupports` (`rv64imac_lift.json`). `Ext_C` is Sail's `hartSupports Zca && (hartSupports Zcf ||
!hartSupports F || xlen != 32) && (hartSupports Zcd || !hartSupports D)`: true. `Ext_Zaamo` and `Ext_Zalrsc` are
false (they are on through A). S, U, Svbare and Sv39 are supported (stage 2); Sv32 (RV32 only), Sv48 and Sv57 are
not. -/
def hartSupports : Ext → Bool
  | .Ext_M | .Ext_A | .Ext_C | .Ext_Zca | .Ext_Zicsr | .Ext_Zicntr | .Ext_Zifencei => true
  | .Ext_S | .Ext_U | .Ext_Svbare | .Ext_Sv39 => true
  | _ => false

def get_xLPE (_p : Priv) : Bool := false

def flen : Nat := 32

/-- Sail's `currentlyEnabled`, its recursive calls written out. -/
def currentlyEnabled (m : Machine) : Ext → Bool
  | .Ext_Zicsr => hartSupports .Ext_Zicsr
  | .Ext_Zicntr => hartSupports .Ext_Zicntr && hartSupports .Ext_Zicsr
  | .Ext_Zifencei => hartSupports .Ext_Zifencei
  | .Ext_U => hartSupports .Ext_U && (_get_Misa_U m.csr.misa == 1#1 && hartSupports .Ext_Zicsr)
  | .Ext_S => hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr)
  | .Ext_Svbare => hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr)
  | .Ext_Sv32 => hartSupports .Ext_Sv32 &&
      (hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr))
  | .Ext_Sv39 => hartSupports .Ext_Sv39 &&
      (hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr))
  | .Ext_Sv48 => hartSupports .Ext_Sv48 &&
      (hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr))
  | .Ext_Sv57 => hartSupports .Ext_Sv57 &&
      (hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr))
  | .Ext_Svnapot | .Ext_Svpbmt => false
  | .Ext_Svrsw60t59b => hartSupports .Ext_Svrsw60t59b &&
      (hartSupports .Ext_Sv39 &&
        (hartSupports .Ext_S && (_get_Misa_S m.csr.misa == 1#1 && hartSupports .Ext_Zicsr)))
  | .Ext_Zicbom | .Ext_Zicboz => false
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
  | .Ext_A => hartSupports .Ext_A && _get_Misa_A m.csr.misa == 1#1
  | .Ext_Zaamo => hartSupports .Ext_Zaamo || (hartSupports .Ext_A && _get_Misa_A m.csr.misa == 1#1)
  | .Ext_Zalrsc => hartSupports .Ext_Zalrsc || (hartSupports .Ext_A && _get_Misa_A m.csr.misa == 1#1)
  | .Ext_Zkr => false

/-- Sail's `virtual_memory_supported`: one of Sv32, Sv39, Sv48, Sv57 is enabled (here: Sv39, which follows misa.S). -/
def virtual_memory_supported (m : Machine) : Bool :=
  currentlyEnabled m .Ext_Sv32 || (currentlyEnabled m .Ext_Sv39 ||
    (currentlyEnabled m .Ext_Sv48 || currentlyEnabled m .Ext_Sv57))

def have_nominal_privLevel (m : Machine) (priv : BitVec 2) : Bool :=
  if priv = 0b00#2 then currentlyEnabled m .Ext_U
  else if priv = 0b01#2 then currentlyEnabled m .Ext_S
  else if priv = 0b10#2 then false
  else true

def lowest_supported_privLevel (m : Machine) : Priv :=
  if currentlyEnabled m .Ext_U then .user else .machine

/-! ## Legalization -/

def ext_veto_disable_C : Bool := false

/-- Sail's `legalize_misa`: C cannot be turned off when the next instruction is not 4-byte aligned. A profile with
`misa` read-only (`Profile64.misaWritable` off) keeps the old value, as Sail does without `writable_misa`. -/
def legalize_misa (s : Machine) (m v : BitVec 64) : BitVec 64 :=
  if (!(sys_enable_writable_misa && s.prof.misaWritable)) ||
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
                          (_update_Misa_A m (if hartSupports .Ext_A then _get_Misa_A v else 0#1))
                          0#1)
                        (if hartSupports .Ext_C then _get_Misa_C v else 0#1))
                      (if hartSupports .Ext_D && _get_Misa_F v == 1#1 then _get_Misa_D v else 0#1))
                    (if hartSupports .Ext_F then _get_Misa_F v else 0#1))
                  0#1)
                (bool_to_bits true))
              (bool_to_bits false))
            (if hartSupports .Ext_M then _get_Misa_M v else 0#1))
          (if hartSupports .Ext_S && _get_Misa_U v == 1#1 then _get_Misa_S v else 0#1))
        (if hartSupports .Ext_U then _get_Misa_U v else 0#1))
      (if hartSupports .Ext_V && (_get_Misa_F v == 1#1 && _get_Misa_D v == 1#1) then _get_Misa_V v
       else 0#1)

/-- Sail's `legalize_mstatus` (RV64: SXL and UXL keep the old value, RV64's 2 from reset; SD is bit 63). -/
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

/-- Sail's `legalize_mip`: the S-mode bits SEI, SSI, STI are writable when S is enabled (Sstc is off). -/
def legalize_mip (s : Machine) (o v : BitVec 64) : BitVec 64 :=
  _update_Minterrupts_STI
    (_update_Minterrupts_SSI
      (_update_Minterrupts_SEI o
        (if currentlyEnabled s .Ext_S then _get_Minterrupts_SEI v else 0#1))
      (if currentlyEnabled s .Ext_S then _get_Minterrupts_SSI v else 0#1))
    (if currentlyEnabled s .Ext_S then
       (if currentlyEnabled s .Ext_Sstc && false then _get_Minterrupts_STI o else _get_Minterrupts_STI v)
     else 0#1)

def legalize_mie (s : Machine) (o v : BitVec 64) : BitVec 64 :=
  _update_Minterrupts_SSI
    (_update_Minterrupts_STI
      (_update_Minterrupts_SEI
        (_update_Minterrupts_MSI
          (_update_Minterrupts_MTI (_update_Minterrupts_MEI o (_get_Minterrupts_MEI v))
            (_get_Minterrupts_MTI v)) (_get_Minterrupts_MSI v))
        (if currentlyEnabled s .Ext_S then _get_Minterrupts_SEI v else 0#1))
      (if currentlyEnabled s .Ext_S then _get_Minterrupts_STI v else 0#1))
    (if currentlyEnabled s .Ext_S then _get_Minterrupts_SSI v else 0#1)

/-- Sail's `legalize_mideleg`: the M-mode interrupt bits (MEI, MTI, MSI) are 0. -/
def legalize_mideleg (_o v : BitVec 64) : BitVec 64 :=
  _update_Minterrupts_MSI (_update_Minterrupts_MTI (_update_Minterrupts_MEI v 0#1) 0#1) 0#1

/-- Sail's `legalize_medeleg`: an M-mode environment call (bit 11) is never delegated. -/
def legalize_medeleg (_o v : BitVec 64) : BitVec 64 := updateSubrange v 11 11 0#1

/-- Sail's `legalize_mcounteren` and `legalize_scounteren`: the low 32 bits, masked by the counters this
configuration has (`sys_writable_hpm_counters[31..3] @ 0b111`). -/
def legalize_counteren (_c : BitVec 32) (v : BitVec 64) : BitVec 32 :=
  v.extractLsb 31 0 &&& (sys_writable_hpm_counters.extractLsb 31 3 ++ 0b111#3)

/-- `config base.writable_fiom` (`rv64imac_lift.json`). -/
def sys_enable_writable_fiom : Bool := true

/-- Sail's `legalize_menvcfg`: FIOM is writable; LPE, CBZE, CBCFE, CBIE and STCE need Zicfilp, Zicboz, Zicbom or
Sstc (all off) and are 0; the other bits keep their value (0 from reset). -/
def legalize_menvcfg (m : Machine) (o v : BitVec 64) : BitVec 64 :=
  let o := updateSubrange o 0 0 (if sys_enable_writable_fiom then _get_Envcfg_FIOM v else 0#1)
  let o := updateSubrange o 2 2 (if hartSupports .Ext_Zicfilp then v.extractLsb 2 2 else 0#1)
  let o := updateSubrange o 7 7 (if currentlyEnabled m .Ext_Zicboz then v.extractLsb 7 7 else 0#1)
  let o := updateSubrange o 6 6 (if currentlyEnabled m .Ext_Zicbom then v.extractLsb 6 6 else 0#1)
  let o := updateSubrange o 5 4
    (if currentlyEnabled m .Ext_Zicbom then (if v.extractLsb 5 4 != 0b10#2 then v.extractLsb 5 4 else 0b00#2)
     else 0b00#2)
  updateSubrange o 63 63 (if currentlyEnabled m .Ext_Sstc then v.extractLsb 63 63 else 0#1)

/-- Sail's `legalize_senvcfg` (as `legalize_menvcfg`, without STCE). -/
def legalize_senvcfg (m : Machine) (o v : BitVec 64) : BitVec 64 :=
  let o := updateSubrange o 0 0 (if sys_enable_writable_fiom then _get_Envcfg_FIOM v else 0#1)
  let o := updateSubrange o 2 2 (if hartSupports .Ext_Zicfilp then v.extractLsb 2 2 else 0#1)
  let o := updateSubrange o 7 7 (if currentlyEnabled m .Ext_Zicboz then v.extractLsb 7 7 else 0#1)
  let o := updateSubrange o 6 6 (if currentlyEnabled m .Ext_Zicbom then v.extractLsb 6 6 else 0#1)
  updateSubrange o 5 4
    (if currentlyEnabled m .Ext_Zicbom then (if v.extractLsb 5 4 != 0b10#2 then v.extractLsb 5 4 else 0b00#2)
     else 0b00#2)

/-- Sail's `extStatus_of_bits … == Dirty`. -/
def extDirty (b : BitVec 2) : Bool := b == 0b11#2

/-- Sail's `lower_mstatus`: the sstatus view of mstatus. -/
def lower_mstatus (m : BitVec 64) : BitVec 64 :=
  let s := updateSubrange 0#64 63 63 (_get_Mstatus_SD m)
  let s := updateSubrange s 33 32 (_get_Mstatus_UXL m)
  let s := updateSubrange s 23 23 (_get_Mstatus_SPELP m)
  let s := updateSubrange s 19 19 (_get_Mstatus_MXR m)
  let s := updateSubrange s 18 18 (_get_Mstatus_SUM m)
  let s := updateSubrange s 16 15 (_get_Mstatus_XS m)
  let s := updateSubrange s 14 13 (_get_Mstatus_FS m)
  let s := updateSubrange s 10 9 (_get_Mstatus_VS m)
  let s := updateSubrange s 8 8 (_get_Mstatus_SPP m)
  let s := updateSubrange s 5 5 (_get_Mstatus_SPIE m)
  updateSubrange s 1 1 (_get_Mstatus_SIE m)

/-- Sail's `lift_sstatus`: mstatus with the fields of the sstatus value `s`. -/
def lift_sstatus (m s : BitVec 64) : BitVec 64 :=
  let dirty := extDirty (_get_Sstatus_FS s) || (extDirty (_get_Sstatus_XS s) || extDirty (_get_Sstatus_VS s))
  let m := _update_Mstatus_SD m (bool_to_bits dirty)
  let m := _update_Mstatus_UXL m (_get_Sstatus_UXL s)
  let m := _update_Mstatus_SPELP m (_get_Sstatus_SPELP s)
  let m := _update_Mstatus_MXR m (_get_Sstatus_MXR s)
  let m := _update_Mstatus_SUM m (_get_Sstatus_SUM s)
  let m := _update_Mstatus_XS m (_get_Sstatus_XS s)
  let m := _update_Mstatus_FS m (_get_Sstatus_FS s)
  let m := _update_Mstatus_VS m (_get_Sstatus_VS s)
  let m := _update_Mstatus_SPP m (_get_Sstatus_SPP s)
  let m := _update_Mstatus_SPIE m (_get_Sstatus_SPIE s)
  _update_Mstatus_SIE m (_get_Sstatus_SIE s)

/-- Sail's `lower_mip` and `lower_mie`: the S-mode view of mip or mie as delegated by `mideleg` (`d`). -/
def lower_mint (m d : BitVec 64) : BitVec 64 :=
  let s := updateSubrange 0#64 9 9 (_get_Minterrupts_SEI m &&& _get_Minterrupts_SEI d)
  let s := updateSubrange s 5 5 (_get_Minterrupts_STI m &&& _get_Minterrupts_STI d)
  updateSubrange s 1 1 (_get_Minterrupts_SSI m &&& _get_Minterrupts_SSI d)

/-- Sail's `legalize_sip` (`lift_sip`): only SSI is writable through sip, when delegated. -/
def legalize_sip (m d v : BitVec 64) : BitVec 64 :=
  if _get_Minterrupts_SSI d == 1#1 then _update_Minterrupts_SSI m (_get_Sinterrupts_SSI v) else m

/-- Sail's `legalize_sie` (`lift_sie`): SEI, STI and SSI, each when delegated. -/
def legalize_sie (m d v : BitVec 64) : BitVec 64 :=
  let m' := _update_Minterrupts_SEI m
    (if _get_Minterrupts_SEI d == 1#1 then _get_Sinterrupts_SEI v else _get_Minterrupts_SEI m)
  let m' := _update_Minterrupts_STI m'
    (if _get_Minterrupts_STI d == 1#1 then _get_Sinterrupts_STI v else _get_Minterrupts_STI m)
  _update_Minterrupts_SSI m'
    (if _get_Minterrupts_SSI d == 1#1 then _get_Sinterrupts_SSI v else _get_Minterrupts_SSI m)

/-- Sail's `satpMode_of_bits` at RV64 (the satp `Mode` field): Bare, Sv39, Sv48, Sv57, or none. -/
inductive SATPMode where | Bare | Sv32 | Sv39 | Sv48 | Sv57
  deriving Repr, DecidableEq, Inhabited

def satpMode_of_bits (m : BitVec 4) : Option SATPMode :=
  if m == 0x0#4 then some .Bare
  else if m == 0x8#4 then some .Sv39
  else if m == 0x9#4 then some .Sv48
  else if m == 0xA#4 then some .Sv57
  else none

/-- Sail's `legalize_satp` at RV64 (every privilege's architecture is RV64 here: MXL, SXL and UXL are 2): a mode
the hart supports is written whole, any other value leaves satp as it was. -/
def legalize_satp (m : Machine) (prev v : BitVec 64) : BitVec 64 :=
  match satpMode_of_bits (_get_Satp64_Mode v) with
  | none => prev
  | some .Bare => if currentlyEnabled m .Ext_Svbare then v else prev
  | some .Sv39 => if currentlyEnabled m .Ext_Sv39 then v else prev
  | some .Sv48 => if currentlyEnabled m .Ext_Sv48 then v else prev
  | some .Sv57 => if currentlyEnabled m .Ext_Sv57 then v else prev
  | some .Sv32 => prev

def legalize_tvec (o v : BitVec 64) : BitVec 64 :=
  match trapVectorMode_of_bits (_get_Mtvec_Mode v) with
  | .TV_Direct => v
  | .TV_Vector => v
  | .TV_Reserved => _update_Mtvec_Mode v (_get_Mtvec_Mode o)

/-- Sail's `legalize_mcountinhibit` on the low 32 bits of the value. -/
def legalize_mcountinhibit (_c : BitVec 32) (v : BitVec 64) : BitVec 32 :=
  v.extractLsb 31 0 &&& (sys_writable_hpm_counters.extractLsb 31 3 ++ 0b101#3)

def legalize_xepc (v : BitVec 64) : BitVec 64 :=
  if hartSupports .Ext_Zca then updateSubrange v 0 0 0#1 else updateSubrange v 1 0 0b00#2

def align_pc (m : Machine) (addr : BitVec 64) : BitVec 64 :=
  if currentlyEnabled m .Ext_Zca then updateSubrange addr 0 0 0#1 else updateSubrange addr 1 0 0b00#2

/-- Sail's `get_xepc`: mepc or sepc, aligned (`align_pc`). User is an internal error in Sail; `RV64_Arch_Model` gives 0
(no caller asks). -/
def get_xepc (m : Machine) (p : Priv) : BitVec 64 :=
  match p with
  | .machine => align_pc m m.csr.mepc
  | .supervisor => align_pc m m.csr.sepc
  | .user => 0#64

/-- Sail's `set_xepc`: the legalized value into mepc or sepc, and the value. -/
def set_xepc (m : Machine) (p : Priv) (value : BitVec 64) : BitVec 64 × Machine :=
  let target := legalize_xepc value
  match p with
  | .machine => (target, m.setCsr { m.csr with mepc := target })
  | .supervisor => (target, m.setCsr { m.csr with sepc := target })
  | .user => (target, m)

def get_mtvec (m : Machine) : BitVec 64 := m.csr.mtvec

def set_mtvec (m : Machine) (value : BitVec 64) : BitVec 64 × Machine :=
  let m := m.setCsr { m.csr with mtvec := legalize_tvec m.csr.mtvec value }
  (m.csr.mtvec, m)

def get_stvec (m : Machine) : BitVec 64 := m.csr.stvec

def set_stvec (m : Machine) (value : BitVec 64) : BitVec 64 × Machine :=
  let m := m.setCsr { m.csr with stvec := legalize_tvec m.csr.stvec value }
  (m.csr.stvec, m)

def tvec_addr (m c : BitVec 64) : Option (BitVec 64) :=
  let base : BitVec 64 := _get_Mtvec_Base m ++ 0b00#2
  match trapVectorMode_of_bits (_get_Mtvec_Mode m) with
  | .TV_Direct => some base
  | .TV_Vector =>
    if _get_Mcause_IsInterrupt c == 1#1 then some (base + ((_get_Mcause_Cause c).zeroExtend 64 <<< 2))
    else some base
  | .TV_Reserved => none

/-! ## Counters -/

def feature_enabled_for_priv (m : Machine) (p : Priv) (machine_enable_bit supervisor_enable_bit : BitVec 1) :
    Bool :=
  match p with
  | .machine => true
  | .supervisor => machine_enable_bit == 1#1
  | .user => machine_enable_bit == 1#1 && (!currentlyEnabled m .Ext_S || supervisor_enable_bit == 1#1)

/-- Sail's `counter_enabled`: `mcounteren` and `scounteren` at the counter's bit. -/
def counter_enabled (m : Machine) (index : Nat) (priv : Priv) : Bool :=
  feature_enabled_for_priv m priv (access m.csr.mcounteren index) (access m.csr.scounteren index)

def counter_priv_filter_bit (reg : BitVec 64) (priv : Priv) : BitVec 1 :=
  match priv with
  | .machine => reg.extractLsb 62 62
  | .supervisor => reg.extractLsb 61 61
  | .user => reg.extractLsb 60 60

def should_inc_mcycle (m : Machine) (priv : Priv) : Bool :=
  _get_Counterin_CY m.csr.mcountinhibit == 0#1 && counter_priv_filter_bit 0#64 priv == 0#1

def should_inc_minstret (m : Machine) (priv : Priv) : Bool :=
  _get_Counterin_IR m.csr.mcountinhibit == 0#1 && counter_priv_filter_bit 0#64 priv == 0#1

/-! ## CSR access -/

def sys_pmp_count : Nat := 0

/-- Sail's `is_CSR_accessible` with `xlen = 64` (`tselect` as the profile's `triggers` setting: Sail's has it). -/
def is_CSR_accessible (m : Machine) (csr : BitVec 12) (priv : Priv) (_isWrite : Bool) : Bool :=
  match csr with
  | 0x301#12 => true
  | 0x300#12 => true
  | 0x310#12 => false
  | 0x747#12 => currentlyEnabled m .Ext_Zkr || hartSupports .Ext_Zicfilp
  | 0x757#12 => false
  | 0x30A#12 => currentlyEnabled m .Ext_U
  | 0x31A#12 => false
  | 0x10A#12 => currentlyEnabled m .Ext_S
  | 0x304#12 => true
  | 0x344#12 => true
  | 0x302#12 => currentlyEnabled m .Ext_S
  | 0x312#12 => false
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
  | 0x7A0#12 => m.prof.triggers
  | 0x105#12 => currentlyEnabled m .Ext_S
  | 0x141#12 => currentlyEnabled m .Ext_S
  | 0x305#12 => true
  | 0x341#12 => true
  | v =>
    let hi := v.extractLsb 11 4
    let idx := v.extractLsb 3 0
    if hi == 0x3A#8 then decide (sys_pmp_count > 4 * idx.toNat) && (access idx 0 == 0#1 || false)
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
      | 0x721#12 => false
      | 0x322#12 => currentlyEnabled m .Ext_Smcntrpmf
      | 0x722#12 => false
      | 0x180#12 => currentlyEnabled m .Ext_S &&
          !(priv == .supervisor && _get_Mstatus_TVM m.csr.mstatus == 1#1)
      | 0xC00#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 0 priv
      | 0xC01#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 1 priv
      | 0xC02#12 => currentlyEnabled m .Ext_Zicntr && counter_enabled m 2 priv
      | 0xC80#12 => false
      | 0xC81#12 => false
      | 0xC82#12 => false
      | 0xB00#12 => currentlyEnabled m .Ext_Zicntr
      | 0xB02#12 => currentlyEnabled m .Ext_Zicntr
      | 0xB80#12 => false
      | 0xB82#12 => false
      | _ => false

def csrAccess (csr : BitVec 12) : BitVec 2 := csr.extractLsb 11 10
def csrPriv (csr : BitVec 12) : BitVec 2 := csr.extractLsb 9 8

def check_CSR_priv (csr : BitVec 12) (p : Priv) : Bool :=
  (privLevel_to_bits p).toNat ≥ (csrPriv csr).toNat

def check_CSR_access (csr : BitVec 12) (isWrite : Bool) : Bool :=
  !(isWrite && csrAccess csr == 0b11#2)

def check_CSR (m : Machine) (csr : BitVec 12) (p : Priv) (isWrite : Bool) : Bool :=
  check_CSR_priv csr p && (check_CSR_access csr isWrite && is_CSR_accessible m csr p isWrite)

/-! ## CSR read and write -/

/-- Sail's RV64 `read_CSR`, on the CSRs accessible here. -/
def read_CSR (m : Machine) (csr : BitVec 12) : BitVec 64 :=
  match csr with
  | 0x301#12 => m.csr.misa
  | 0x300#12 => m.csr.mstatus
  | 0x304#12 => m.csr.mie
  | 0x344#12 => m.csr.mip
  | 0x342#12 => m.csr.mcause
  | 0x343#12 => m.csr.mtval
  | 0x340#12 => m.csr.mscratch
  | 0x320#12 => m.csr.mcountinhibit.zeroExtend 64
  | 0xF11#12 => 0#64
  | 0xF12#12 => 0#64
  | 0xF13#12 => 0#64
  | 0xF14#12 => 0#64
  | 0xF15#12 => 0#64
  | 0x7A0#12 => ~~~m.csr.tselect
  | 0x305#12 => get_mtvec m
  | 0x341#12 => get_xepc m .machine
  | 0xC00#12 => m.csr.mcycle
  | 0xC01#12 => m.csr.mtime
  | 0xC02#12 => m.csr.minstret
  | 0xB00#12 => m.csr.mcycle
  | 0xB02#12 => m.csr.minstret
  | 0x302#12 => m.csr.medeleg
  | 0x303#12 => m.csr.mideleg
  | 0x306#12 => m.csr.mcounteren.zeroExtend 64
  | 0x30A#12 => m.csr.menvcfg
  | 0x100#12 => lower_mstatus m.csr.mstatus
  | 0x104#12 => lower_mint m.csr.mie m.csr.mideleg
  | 0x144#12 => lower_mint m.csr.mip m.csr.mideleg
  | 0x105#12 => get_stvec m
  | 0x140#12 => m.csr.sscratch
  | 0x141#12 => get_xepc m .supervisor
  | 0x142#12 => m.csr.scause
  | 0x143#12 => m.csr.stval
  | 0x180#12 => m.csr.satp
  | 0x106#12 => m.csr.scounteren.zeroExtend 64
  | 0x10A#12 => m.csr.senvcfg
  | _ => 0#64

/-- Sail's RV64 `write_CSR`, on the CSRs accessible here: Sail's `Ok` value and the new machine. -/
def write_CSR (m : Machine) (csr : BitVec 12) (value : BitVec 64) : BitVec 64 × Machine :=
  match csr with
  | 0x301#12 =>
    let m := m.setCsr { m.csr with misa := legalize_misa m m.csr.misa value }
    (m.csr.misa, m)
  | 0x300#12 =>
    let m := m.setCsr { m.csr with mstatus := legalize_mstatus m m.csr.mstatus value }
    (m.csr.mstatus, m)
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
    (m.csr.mcountinhibit.zeroExtend 64, m)
  | 0x7A0#12 =>
    let m := m.setCsr { m.csr with tselect := value }
    (m.csr.tselect, m)
  | 0x305#12 => set_mtvec m value
  | 0x341#12 => set_xepc m .machine value
  | 0xB00#12 =>
    let m := m.setCsr { m.csr with mcycle := value }
    (value, m)
  | 0xB02#12 =>
    let m := m.setCsr { m.csr with minstret := value }
    let m := { m with minstret_increment := false }
    (value, m)
  | 0x302#12 =>
    let m := m.setCsr { m.csr with medeleg := legalize_medeleg m.csr.medeleg value }
    (m.csr.medeleg, m)
  | 0x303#12 =>
    let m := m.setCsr { m.csr with mideleg := legalize_mideleg m.csr.mideleg value }
    (m.csr.mideleg, m)
  | 0x306#12 =>
    let m := m.setCsr { m.csr with mcounteren := legalize_counteren m.csr.mcounteren value }
    (m.csr.mcounteren.zeroExtend 64, m)
  | 0x30A#12 =>
    let m := m.setCsr { m.csr with menvcfg := legalize_menvcfg m m.csr.menvcfg value }
    (m.csr.menvcfg, m)
  | 0x100#12 =>
    let m := m.setCsr { m.csr with mstatus := legalize_mstatus m m.csr.mstatus (lift_sstatus m.csr.mstatus value) }
    (lower_mstatus m.csr.mstatus, m)
  | 0x104#12 =>
    let m := m.setCsr { m.csr with mie := legalize_sie m.csr.mie m.csr.mideleg value }
    (lower_mint m.csr.mie m.csr.mideleg, m)
  | 0x144#12 =>
    let m := m.setCsr { m.csr with mip := legalize_sip m.csr.mip m.csr.mideleg value }
    (lower_mint m.csr.mip m.csr.mideleg, m)
  | 0x105#12 => set_stvec m value
  | 0x140#12 =>
    let m := m.setCsr { m.csr with sscratch := value }
    (m.csr.sscratch, m)
  | 0x141#12 => set_xepc m .supervisor value
  | 0x142#12 =>
    let m := m.setCsr { m.csr with scause := value }
    (m.csr.scause, m)
  | 0x143#12 =>
    let m := m.setCsr { m.csr with stval := value }
    (m.csr.stval, m)
  | 0x180#12 =>
    let m := m.setCsr { m.csr with satp := legalize_satp m m.csr.satp value }
    (m.csr.satp, m)
  | 0x106#12 =>
    let m := m.setCsr { m.csr with scounteren := legalize_counteren m.csr.scounteren value }
    (m.csr.scounteren.zeroExtend 64, m)
  | 0x10A#12 =>
    let m := m.setCsr { m.csr with senvcfg := legalize_senvcfg m m.csr.senvcfg value }
    (m.csr.senvcfg, m)
  | _ => (0#64, m)

end LIFTRV64Sail.RV64_Arch_Model
