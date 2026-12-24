/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine`: the software TLB

The fast path translates every fetch, load and store. In Bare mode the physical address is the virtual one. In Sv39
it looks the address up in a software TLB: a copy of Sail's own TLB (`RV64_Arch_Model.Machine.tlb`, 64 slots), reduced to
what a hit needs, in two `Vector UInt64 64`:
- `tags[i]`: the virtual page number (the address shifted right by 12, 52 bits) of the entry in Sail's slot `i`;
- `pas[i]`: the physical page base (`ppn << 12`) with three permission bits in its low bits: bit 0 fetch, bit 1
  read, bit 2 write.

Slot `i` holds an entry when Sail's slot `i` holds one for a 4 KiB page (`levelMask = 0`) that matches the current
ASID or is global and whose page number is a sign-extended 27-bit number (`match_TLB_Entry` on that number). A
permission bit is set when Sail's hit path for that access type passes in the current effective privilege, with the
current MXR and SUM: `check_PTE_permission`, and no A/D update needed (`update_PTE_Bits` gives none). Any other slot
gets a tag no address has (all ones: an address shifted right by 12 is below 2^52).

The table is built from the machine (`tagsOf`, `pasOf`, with Sail's own functions) at every step of the slow path
(`Fast_Engine/State.lean`: `hotOf`), so it follows every change of Sail's TLB, `satp`, `mstatus` and the privilege:
those happen only on the slow path. A store to a page table needs no flush: a hit of Sail's TLB reads no memory.
Superpages get no entry (Sail keeps them in slot 0); their accesses take the slow path.

`look tags pas bit va`: slot `(va >>> 12) &&& 63`; a hit when its tag is `va >>> 12` and its bit `bit` is set; then
the physical address `base ||| (va &&& 0xFFF)`. A miss gives 0, which is not RAM, so the fast path's RAM check
(`ramOK`) sends the step to the slow path, and no `Option` is built. The tag test implies the address is canonical.

Nothing is proved here yet.
-/
import LIFTRV64Sail.RV64_Arch_Model.Step

namespace LIFTRV64Sail.Fast_Engine

open LIFTRV

/-- The tag of an empty slot: no address shifted right by 12 is all ones. -/
def noTag : UInt64 := 0xFFFFFFFFFFFFFFFF

/-- Is the translation mode Bare. -/
def isBare : RV64_Arch_Model.SATPMode → Bool
  | .Bare => true
  | _ => false

/-- The privilege of an instruction fetch (`effectivePrivilege`: MPRV does not apply). -/
def privF (a : RV64_Arch_Model.Machine) : Priv :=
  RV64_Arch_Model.effectivePrivilege .InstructionFetch a.csr.mstatus a.priv

/-- The privilege of a data access (`effectivePrivilege`: Read, Write and ReadWrite give the same). -/
def privD (a : RV64_Arch_Model.Machine) : Priv :=
  RV64_Arch_Model.effectivePrivilege .Read a.csr.mstatus a.priv

/-- Fetches are not translated (Bare mode in the fetch's privilege). -/
def bareFOf (a : RV64_Arch_Model.Machine) : Bool := isBare (RV64_Arch_Model.translationMode a (privF a))

/-- Data accesses are not translated (Bare mode in the data's privilege). -/
def bareDOf (a : RV64_Arch_Model.Machine) : Bool := isBare (RV64_Arch_Model.translationMode a (privD a))

/-- The 27-bit page number of an entry (its `vpn`'s low bits). -/
def entVpn (e : RV64_Arch_Model.TLB_Entry) : BitVec 27 := e.vpn.extractLsb 26 0

/-- The entry is one the software TLB keeps: a 4 KiB page, matching the current ASID (or global), whose page number
is the sign extension of its low 27 bits (`match_TLB_Entry` at that number). -/
def entOK (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.TLB_Entry) : Bool :=
  e.levelMask == 0#45 &&
    RV64_Arch_Model.match_TLB_Entry e (RV64_Arch_Model._get_Satp64_Asid a.csr.satp) ((entVpn e).signExtend 45)

/-- Sail's hit path passes for the access type `ac` in the privilege `p` (`translate_TLB_hit`: the permission, and
no A/D update). -/
def hitOK (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.TLB_Entry) (ac : RV64_Arch_Model.AccessType) (p : Priv) : Bool :=
  RV64_Arch_Model.check_PTE_permission ac p (RV64_Arch_Model._get_Mstatus_MXR a.csr.mstatus == 1#1)
      (RV64_Arch_Model._get_Mstatus_SUM a.csr.mstatus == 1#1) (e.pte.extractLsb 7 0) &&
    (RV64_Arch_Model.update_PTE_Bits e.pte ac).isNone

/-- The tag of a slot of Sail's TLB: the page number sign-extended to 52 bits, or `noTag`. -/
def tagOf (a : RV64_Arch_Model.Machine) : Option RV64_Arch_Model.TLB_Entry → UInt64
  | some e => if entOK a e then ⟨((entVpn e).signExtend 52).setWidth 64⟩ else noTag
  | none => noTag

/-- The physical page base and the permission bits of a slot of Sail's TLB (0 when it has no entry). -/
def paOf (a : RV64_Arch_Model.Machine) : Option RV64_Arch_Model.TLB_Entry → UInt64
  | some e =>
    if entOK a e then
      let pf := privF a
      let pd := privD a
      ⟨e.ppn.setWidth 64 <<< 12⟩ ||| (if hitOK a e .InstructionFetch pf then 1 else 0) |||
        (if hitOK a e .Read pd then 2 else 0) ||| (if hitOK a e .Write pd then 4 else 0)
    else 0
  | none => 0

/-- The software TLB's tags, slot for slot. -/
def tagsOf (a : RV64_Arch_Model.Machine) : Vector UInt64 64 := Vector.ofFn fun i => tagOf a a.tlb[i]

/-- The software TLB's physical bases and permission bits, slot for slot. -/
def pasOf (a : RV64_Arch_Model.Machine) : Vector UInt64 64 := Vector.ofFn fun i => paOf a a.tlb[i]

/-! ## The lookup -/

theorem slot_lt (va : UInt64) : ((va >>> 12) &&& 63).toUSize.toNat < 64 := by
  have h : ((va >>> 12) &&& 63).toNat < 64 := by
    rw [UInt64.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)
  rw [UInt64.toNat_toUSize]
  have hs : 64 ≤ 2 ^ System.Platform.numBits := by
    rcases System.Platform.numBits_eq with h | h <;> rw [h] <;> decide
  rw [Nat.mod_eq_of_lt (by omega)]; exact h

/-- The slot of `va`: the low six bits of its page number. -/
@[inline] def slot (va : UInt64) : USize := ((va >>> 12) &&& 63).toUSize

/-- The lookup of `va` for the permission bit `bit` (1 fetch, 2 read, 4 write): its physical address on a hit, 0 on
a miss. -/
@[inline] def look (tags pas : Vector UInt64 64) (bit va : UInt64) : UInt64 :=
  let t := va >>> 12
  if tags.uget (slot va) (slot_lt va) == t then
    let e := pas.uget (slot va) (slot_lt va)
    if e &&& bit != 0 then (e &&& 0xFFFFFFFFFFFFF000) ||| (va &&& 0xFFF) else 0
  else 0

end LIFTRV64Sail.Fast_Engine
