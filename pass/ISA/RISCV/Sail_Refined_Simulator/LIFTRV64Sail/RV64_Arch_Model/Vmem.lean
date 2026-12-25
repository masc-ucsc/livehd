/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 2), `RV64_Arch_Model`: Sv39 translation, the page walk and the TLB

Mirrors Sail's address translation (`sys/vmem_pte.sail`, `sys/vmem_ptw.sail`, `sys/vmem_tlb.sail`,
`sys/vmem.sail`; `LeanRV64IMAC/{VmemPte,VmemPtw,VmemTlb,Vmem}.lean`) in this configuration: Sv39 is the only
translated mode (`legalize_satp` accepts Bare and Sv39 only), A and D are not updated by the hart
(`memory.translation.dirty_update = false`: an access that needs an update is a page fault), and there is no PMP.

**The TLB is Sail's.** `translateAddr` looks the virtual page number up in the TLB (its slot: the low six bits of
the page number); on a hit it checks the cached PTE; on a miss it walks the page table and, when the leaf needs no
A/D update, adds the entry at the slot of the page number with its low `9 * level` bits cleared (so a superpage's
entry lands in slot 0, as in Sail). `flush_TLB` (SFENCE.VMA) empties the entries an address and an ASID select.
`translateAddr` returns the new machine (its TLB); the machine is otherwise unchanged.

Sail's internal errors (an M-mode permission check, a reserved satp mode, an architecture other than RV64) are
not reachable here; `RV64_Arch_Model` gives a fixed value for them, marked where it does.
-/
import LIFTRV64Sail.RV64_Arch_Model.Mem

namespace LIFTRV64Sail.RV64_Arch_Model

open LIFTRV

/-! ## PTEs (`vmem_pte.sail`) -/

/-- Sail's `ext_bits_of_PTE` at 64 bits: bits 63..54. -/
def ext_bits_of_PTE (pte : BitVec 64) : BitVec 10 := pte.extractLsb 63 54

/-- Sail's `PPN_of_PTE` at 64 bits: bits 53..10. -/
def PPN_of_PTE (pte : BitVec 64) : BitVec 44 := pte.extractLsb 53 10

def pte_is_non_leaf (f : BitVec 8) : Bool :=
  _get_PTE_Flags_X f == 0#1 && (_get_PTE_Flags_W f == 0#1 && _get_PTE_Flags_R f == 0#1)

/-- Sail's `pte_is_invalid`. -/
def pte_is_invalid (m : Machine) (f : BitVec 8) (e : BitVec 10) : Bool :=
  _get_PTE_Flags_V f == 0#1 ||
  ((_get_PTE_Flags_W f == 1#1 && _get_PTE_Flags_R f == 0#1) ||
  ((_get_PTE_Ext_N e != 0#1 && !currentlyEnabled m .Ext_Svnapot) ||
  ((_get_PTE_Ext_PBMT e != 0#2 && !currentlyEnabled m .Ext_Svpbmt) ||
  ((_get_PTE_Ext_RSW_60t59b e != 0#2 && !currentlyEnabled m .Ext_Svrsw60t59b) ||
  _get_PTE_Ext_reserved e != 0#5))))

/-- Sail's `is_load_store`. -/
def is_load_store : AccessType → Bool
  | .InstructionFetch => false
  | _ => true

/-- Sail's `check_PTE_permission`: the access type's permission and the privilege's. A Machine-mode check is an
internal error in Sail (Machine never translates); `RV64_Arch_Model` gives `false`. -/
def check_PTE_permission (ac : AccessType) (priv : Priv) (mxr do_sum : Bool) (f : BitVec 8) : Bool :=
  let pte_U := _get_PTE_Flags_U f == 1#1
  let pte_R := _get_PTE_Flags_R f == 1#1
  let pte_W := _get_PTE_Flags_W f == 1#1
  let pte_X := _get_PTE_Flags_X f == 1#1
  let access_ok : Bool := match ac with
    | .Read => pte_R || (pte_X && mxr)
    | .Write => pte_W
    | .ReadWrite => pte_W && (pte_R || (pte_X && mxr))
    | .InstructionFetch => pte_X
  let priv_ok : Bool := match priv with
    | .user => pte_U
    | .supervisor => !pte_U || (do_sum && is_load_store ac)
    | .machine => false
  access_ok && priv_ok

/-- Sail's `update_PTE_Bits`: the PTE with A (and D for a write) set, when it needs that. -/
def update_PTE_Bits (pte : BitVec 64) (a : AccessType) : Option (BitVec 64) :=
  let f : BitVec 8 := pte.extractLsb 7 0
  let update_d := _get_PTE_Flags_D f == 0#1 && (match a with
    | .InstructionFetch => false | .Read => false | .Write => true | .ReadWrite => true)
  let update_a := _get_PTE_Flags_A f == 0#1
  if update_d || update_a then
    let f := _update_PTE_Flags_D (_update_PTE_Flags_A f 1#1) (if update_d then 1#1 else _get_PTE_Flags_D f)
    some (updateSubrange pte 7 0 f)
  else none

/-- `memory.translation.dirty_update` (`rv64imac_lift.json`): false, a needed A/D update is a page fault. -/
def plat_enable_dirty_update : Bool := false

/-! ## The page walk (`vmem_ptw.sail`, `vmem.sail`) -/

/-- Sail's `PTW_Error` (no extension errors in this configuration). -/
inductive PTW_Error where
  | PTW_Invalid_Addr | PTW_Access | PTW_Invalid_PTE | PTW_No_Permission | PTW_Misaligned | PTW_PTE_Update
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `translationException`. -/
def translationException (a : AccessType) (f : PTW_Error) : ExceptionType :=
  match a, f with
  | .ReadWrite, .PTW_Access => .E_SAMO_Access_Fault
  | .ReadWrite, _ => .E_SAMO_Page_Fault
  | .Read, .PTW_Access => .E_Load_Access_Fault
  | .Read, _ => .E_Load_Page_Fault
  | .Write, .PTW_Access => .E_SAMO_Access_Fault
  | .Write, _ => .E_SAMO_Page_Fault
  | .InstructionFetch, .PTW_Access => .E_Fetch_Access_Fault
  | .InstructionFetch, _ => .E_Fetch_Page_Fault

/-- Sail's `PTW_Output` at Sv39. -/
structure PTW_Output where
  ppn     : BitVec 44
  pte     : BitVec 64
  pteAddr : BitVec 64
  level   : Nat
  global  : Bool
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `pt_walk` at Sv39 (`sv_width = 39`: 9-bit VPN parts, 8-byte PTEs): steps 2-8 of the spec's
translation, from the table at `pt_base` and level `level` down. A PTE is read as Sail's `read_pte` does (a data
read through the memory map, `mem_read`). -/
def pt_walk (m : Machine) (vpn : BitVec 27) (ac : AccessType) (priv : Priv) (mxr do_sum : Bool)
    (pt_base : BitVec 44) (level : Nat) (global : Bool) : Result PTW_Output PTW_Error :=
  let vpn_i : BitVec 9 := vpn.extractLsb' (level * 9) 9
  let pte_addr : BitVec 64 := ((pt_base ++ vpn_i) ++ 0#3).zeroExtend 64
  match mem_read m .Read pte_addr 8 with
  | .Err _ => .Err .PTW_Access
  | .Ok pte =>
    let pte : BitVec 64 := pte.cast (by decide)
    let f : BitVec 8 := pte.extractLsb 7 0
    let e := ext_bits_of_PTE pte
    if pte_is_invalid m f e then .Err .PTW_Invalid_PTE
    else
      let ppn := PPN_of_PTE pte
      let global := global || _get_PTE_Flags_G f == 1#1
      if pte_is_non_leaf f then
        match level with
        | 0 => .Err .PTW_Invalid_PTE
        | l + 1 => pt_walk m vpn ac priv mxr do_sum ppn l global
      else
        if level > 0 && ppn.extractLsb' 0 (9 * level) != 0#(9 * level) then .Err .PTW_Misaligned
        else if !check_PTE_permission ac priv mxr do_sum f then .Err .PTW_No_Permission
        else
          let ppn : BitVec 44 :=
            if level > 0 then
              ((ppn >>> (9 * level)) <<< (9 * level)) ||| (vpn.zeroExtend 44 &&& ((1#44 <<< (9 * level)) - 1#44))
            else ppn
          .Ok { ppn := ppn, pte := pte, pteAddr := pte_addr, level := level, global := global }
termination_by level

/-! ## The TLB (`vmem_tlb.sail`) -/

/-- Sail's `tlb_get_ppn` at Sv39: the cached PPN with the page number's bits below the entry's level. -/
def tlb_get_ppn (ent : TLB_Entry) (vpn : BitVec 27) : BitVec 44 :=
  let vpn : BitVec 64 := vpn.signExtend 64
  let levelMask : BitVec 64 := ent.levelMask.zeroExtend 64
  let ppn : BitVec 64 := ent.ppn.zeroExtend 64
  (ppn ||| (vpn &&& levelMask)).truncate 44

/-- Sail's `tlb_hash`: the low six bits of the page number. -/
def tlb_hash (vpn : BitVec 27) : Nat := (vpn.extractLsb 5 0).toNat

def match_TLB_Entry (ent : TLB_Entry) (asid : BitVec 16) (vpn : BitVec 45) : Bool :=
  (ent.global || ent.asid == asid) && ent.vpn == (vpn &&& ~~~ent.levelMask)

def flush_TLB_Entry (ent : TLB_Entry) (asid : Option (BitVec 16)) (vaddr : Option (BitVec 64)) : Bool :=
  let asid_matches : Bool := match asid with
    | some a => ent.asid == a && !ent.global
    | none => true
  let addr_matches : Bool := match vaddr with
    | some v => ent.vpn == (v.extractLsb 56 12 &&& ~~~ent.levelMask)
    | none => true
  asid_matches && addr_matches

/-- Sail's `lookup_TLB`. -/
def lookup_TLB (m : Machine) (asid : BitVec 16) (vpn : BitVec 27) : Option (Nat × TLB_Entry) :=
  let index := tlb_hash vpn
  match m.tlb[index]! with
  | none => none
  | some entry => if match_TLB_Entry entry asid (vpn.signExtend 45) then some (index, entry) else none

/-- Sail's `add_to_TLB` at Sv39: the entry, its page numbers cleared below the level, into the slot of the cleared
page number. -/
def add_to_TLB (m : Machine) (asid : BitVec 16) (vpn : BitVec 27) (ppn : BitVec 44) (pte pteAddr : BitVec 64)
    (level : Nat) (global : Bool) : Machine :=
  let shift := level * 9
  let levelMask : BitVec 45 := (1#45 <<< shift) - 1#45
  let vpn := vpn &&& ~~~(levelMask.truncate 27)
  let ppn := ppn &&& ~~~(levelMask.truncate 44)
  let entry : TLB_Entry :=
    { asid := asid, global := global, pte := pte, pteAddr := pteAddr, levelMask := levelMask,
      vpn := vpn.signExtend 45, ppn := ppn }
  let index := tlb_hash vpn
  { m with tlb := m.tlb.setIfInBounds index (some entry) }

/-- Sail's `flush_TLB` (SFENCE.VMA): every entry that `flush_TLB_Entry` selects is emptied. -/
def flush_TLB (m : Machine) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) : Machine :=
  { m with tlb := m.tlb.map fun e => match e with
      | some entry => if flush_TLB_Entry entry asid addr then none else some entry
      | none => none }

/-! ## Translation (`vmem.sail`) -/

/-- Sail's `translate_TLB_hit`: the cached PTE's permission, and its A/D bits (no update: a page fault). -/
def translate_TLB_hit (ent : TLB_Entry) (vpn : BitVec 27) (ac : AccessType) (priv : Priv) (mxr do_sum : Bool) :
    Result (BitVec 44) PTW_Error :=
  let pte := ent.pte
  let f : BitVec 8 := pte.extractLsb 7 0
  if !check_PTE_permission ac priv mxr do_sum f then .Err .PTW_No_Permission
  else match update_PTE_Bits pte ac with
    | none => .Ok (tlb_get_ppn ent vpn)
    | some _ => .Err .PTW_PTE_Update   -- `plat_enable_dirty_update` is false

/-- Sail's `translate_TLB_miss`: the walk from level 2; a leaf that needs no A/D update goes into the TLB. -/
def translate_TLB_miss (m : Machine) (asid : BitVec 16) (base_ppn : BitVec 44) (vpn : BitVec 27) (ac : AccessType)
    (priv : Priv) (mxr do_sum : Bool) : Result (BitVec 44) PTW_Error × Machine :=
  match pt_walk m vpn ac priv mxr do_sum base_ppn 2 false with
  | .Err f => (.Err f, m)
  | .Ok o =>
    match update_PTE_Bits o.pte ac with
    | none => (.Ok o.ppn, add_to_TLB m asid vpn o.ppn o.pte o.pteAddr o.level o.global)
    | some _ => (.Err .PTW_PTE_Update, m)   -- `plat_enable_dirty_update` is false

/-- Sail's `translate`: a TLB hit, or a miss and a walk. -/
def translate (m : Machine) (asid : BitVec 16) (base_ppn : BitVec 44) (vpn : BitVec 27) (ac : AccessType)
    (priv : Priv) (mxr do_sum : Bool) : Result (BitVec 44) PTW_Error × Machine :=
  match lookup_TLB m asid vpn with
  | some (_, ent) => (translate_TLB_hit ent vpn ac priv mxr do_sum, m)
  | none => translate_TLB_miss m asid base_ppn vpn ac priv mxr do_sum

/-- Sail's `translationMode`: Bare in Machine mode, else satp's mode (Bare or Sv39 here; satp holds no other mode,
`legalize_satp`; Sail's internal error for a reserved mode is Bare here). -/
def translationMode (m : Machine) (priv : Priv) : SATPMode :=
  if priv == .machine then .Bare
  else (satpMode_of_bits (_get_Satp64_Mode m.csr.satp)).getD .Bare

/-- **Sail's `translateAddr`**: the physical address of `vAddr` for the access type, or its fault, and the machine
after (its TLB). Bare: the address itself. Sv39 (the only other mode satp holds here): the address must be the
sign extension of its low 39 bits; then the TLB or the walk, with the effective privilege (MPRV), MXR and SUM. -/
def translateAddr (m : Machine) (vAddr : BitVec 64) (ac : AccessType) : Result (BitVec 64) ExceptionType × Machine :=
  let effPriv := effectivePrivilege ac m.csr.mstatus m.priv
  match translationMode m effPriv with
  | .Bare => (.Ok vAddr, m)
  | _ =>
    let svAddr : BitVec 39 := vAddr.extractLsb 38 0
    if vAddr != svAddr.signExtend 64 then (.Err (translationException ac .PTW_Invalid_Addr), m)
    else
      let mxr := _get_Mstatus_MXR m.csr.mstatus == 1#1
      let do_sum := _get_Mstatus_SUM m.csr.mstatus == 1#1
      let asid := _get_Satp64_Asid m.csr.satp
      let base_ppn := _get_Satp64_PPN m.csr.satp
      match translate m asid base_ppn (svAddr.extractLsb 38 12) ac effPriv mxr do_sum with
      | (.Ok ppn, m') => (.Ok ((ppn ++ vAddr.extractLsb 11 0).zeroExtend 64), m')
      | (.Err f, m') => (.Err (translationException ac f), m')

/-- The physical address of `vAddr` (the translation's result, its TLB fill dropped). -/
def xlatPA (m : Machine) (vAddr : BitVec 64) (ac : AccessType) : Result (BitVec 64) ExceptionType :=
  (translateAddr m vAddr ac).1

/-- The TLB fill of a translation (`translateAddr`'s machine; unchanged when the translation fails). -/
def xlatFill (m : Machine) (vAddr : BitVec 64) (ac : AccessType) : Machine := (translateAddr m vAddr ac).2

end LIFTRV64Sail.RV64_Arch_Model
