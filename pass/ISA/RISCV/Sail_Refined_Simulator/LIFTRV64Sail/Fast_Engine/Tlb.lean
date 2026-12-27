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
Superpages get no entry in these tables (Sail keeps them in slot 0); the superpage below covers them.

**The superpage** (`Sp`, `spOf`). Sail puts a 2 MiB or 1 GiB page's entry in slot 0 (`add_to_TLB` clears the page
number's low bits before hashing it), so its lookup hits only for the page numbers whose low six bits are 0; every
other access to the superpage walks the page table again and puts the same entry back in slot 0. The software TLB keeps
the entry of slot 0 when it is a superpage the walk would build again (`sp1OK`, 2 MiB; `sp2OK`, 1 GiB: its fields are
the ones `add_to_TLB` writes for its own walk under the current `satp`, its PTEs are valid with no extension bits,
the PTEs' addresses are plain RAM, and no other slot holds a superpage), with
- `tag`, `sh`: an address is in the superpage when `(va >>> 12) >>> sh = tag` (the page number of the superpage,
  sign-extended: the test implies the address is canonical; two addresses in one 4 KiB page pass it together);
- `off`: the offset mask, `2^(12 + sh) - 1`; `base`: the physical base with the permission bits of `paOf` in its low bits;
- the PTEs the walk reads: the leaf's address `la` and value `lv`; for a 2 MiB page the root table's entry at `ra`,
  of which the walk depends on the bits `rm` (valid, not a leaf, no extension bits, its PPN, and its G bit unless the
  leaf's G bit makes the entry global anyway) and needs their values `re`. For a 1 GiB page the leaf is the root
  table's entry: `ra = la` and `rm = re = 0`.
`lookSP` reads both PTEs from the pages and compares them: then Sail's lookup either hits the entry in slot 0 or walks
these PTEs and puts the same entry back, so the translation gives the superpage's address and leaves the machine
unchanged. Otherwise it gives 0.

`look tags pas sp pages bit va`: on a tag hit in the 4 KiB table, its entry (0 when its bit `bit` is not set: Sail uses
that entry and faults); on a tag miss, the superpage (`lookSP`).

`rd64` (the double word at an 8-aligned address of the pages) is here because `lookSP` reads the PTEs with it.

The lookups are proved against Sail's translation in `Fast_Arch_Proof/Xlat.lean`.
-/
import LIFTRV64Sail.RV64_Arch_Model.Step
import LIFTRV32Sail.Fast_Engine.Mem

namespace LIFTRV64Sail.Fast_Engine

open LIFTRV LIFTRV32Sail.Fast_Engine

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

/-! ## Superpages -/

/-- The bounds `(hlo, hhi)` of the HTIF window: `[tohost, tohost + 8)`, as Sail's `within_htif_writable` computes it
(`tohost + 8` on 64 bits). Without HTIF, `(0, 0)`: every access is outside. -/
def hBounds : Option (BitVec 64) → UInt64 × UInt64
  | none => (0, 0)
  | some b => (⟨b⟩, ⟨b + BitVec.ofNat 64 RV64_Arch_Model.htif_tohost_size⟩)


/-- The leaf PTE's tests in Sail's walk that do not depend on the access, at a superpage of `9 * l` page-number bits:
no extension bits (so `pte_is_invalid` reads no extension flag), valid, not W without R, a leaf, and its PPN aligned
to the superpage (the walk's misaligned test). -/
def leafOK (p : BitVec 64) (l : Nat) : Bool :=
  let f : BitVec 8 := p.extractLsb 7 0
  RV64_Arch_Model.ext_bits_of_PTE p == 0#10 && RV64_Arch_Model._get_PTE_Flags_V f == 1#1 &&
    !(RV64_Arch_Model._get_PTE_Flags_W f == 1#1 && RV64_Arch_Model._get_PTE_Flags_R f == 0#1) &&
    !RV64_Arch_Model.pte_is_non_leaf f &&
    (RV64_Arch_Model.PPN_of_PTE p).extractLsb' 0 (9 * l) == 0#(9 * l)

/-- The current ASID (`satp`'s). -/
def asidOf (a : RV64_Arch_Model.Machine) : BitVec 16 := RV64_Arch_Model._get_Satp64_Asid a.csr.satp

/-- The address of the root table's entry the walk reads first for the page number `rv` (Sail's `pt_walk` at level 2
from `satp`'s PPN). -/
def rootA (a : RV64_Arch_Model.Machine) (rv : BitVec 27) : BitVec 64 :=
  ((RV64_Arch_Model._get_Satp64_PPN a.csr.satp ++ rv.extractLsb' (2 * 9) 9) ++ 0#3).zeroExtend 64

/-- An 8-aligned double word at the physical address `pa` is plain RAM, with the HTIF window's bounds `hb`
(`ramOK` with the mask 7, `Fast_Engine/Mem.lean`). -/
def ramOK8 (hb : UInt64 × UInt64) (pa : UInt64) : Bool :=
  pa &&& 7 == 0 && pa ≥ 0x80000000 && pa < 0x100000000 && (pa + 8 < hb.1 || pa ≥ hb.2)

/-- No slot but slot 0 holds a superpage entry (Sail puts every superpage in slot 0), so a lookup in any other slot
is a lookup of 4 KiB entries. -/
def othersSmall (a : RV64_Arch_Model.Machine) : Bool :=
  (List.finRange 64).all fun i => i.val == 0 || match a.tlb[i] with
    | some e => e.levelMask == 0#45
    | none => true

/-- The G bit of a PTE. -/
def gOf (p : BitVec 64) : Bool := RV64_Arch_Model._get_PTE_Flags_G (p.extractLsb 7 0) == 1#1

/-- The root table's entry's page: the table of the leaf PTE of a 2 MiB page (its address's bits 55..12). -/
def tblOf (e : RV64_Arch_Model.TLB_Entry) : BitVec 44 := e.pteAddr.extractLsb 55 12

/-- **A 2 MiB entry the walk builds again**: Sail's `add_to_TLB` writes exactly these fields for the walk of its page
number under the current `satp`, through a root table entry that points to `tblOf e`, with its G bit as `e.global`
needs it. -/
def sp1OK (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.TLB_Entry) : Bool :=
  let hb := hBounds a.htif.tohost_base
  e.levelMask == 0x1FF#45 && e.asid == asidOf a && e.vpn == (entVpn e).signExtend 45 &&
    (entVpn e).extractLsb' 0 9 == 0#9 && leafOK e.pte 1 && e.ppn == RV64_Arch_Model.PPN_of_PTE e.pte &&
    e.pteAddr == ((tblOf e ++ (entVpn e).extractLsb' (1 * 9) 9) ++ 0#3).zeroExtend 64 &&
    (!gOf e.pte || e.global) && ramOK8 hb ⟨rootA a (entVpn e)⟩ && ramOK8 hb ⟨e.pteAddr⟩ && othersSmall a

/-- **A 1 GiB entry the walk builds again**: its leaf is the root table's entry for its page number. -/
def sp2OK (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.TLB_Entry) : Bool :=
  let hb := hBounds a.htif.tohost_base
  e.levelMask == 0x3FFFF#45 && e.asid == asidOf a && e.vpn == (entVpn e).signExtend 45 &&
    (entVpn e).extractLsb' 0 18 == 0#18 && leafOK e.pte 2 && e.ppn == RV64_Arch_Model.PPN_of_PTE e.pte &&
    e.pteAddr == rootA a (entVpn e) && e.global == gOf e.pte && ramOK8 hb ⟨e.pteAddr⟩ && othersSmall a

/-- The software TLB's superpage (`lookSP`). -/
structure Sp where
  /-- `(va >>> 12) >>> sh` of the addresses in the superpage (`noTag`: none kept) -/
  tag  : UInt64
  /-- 9 (2 MiB) or 18 (1 GiB) -/
  sh   : UInt64
  /-- the offset mask, `2 ^ (12 + sh) - 1` -/
  off  : UInt64
  /-- the physical base, with the permission bits 1 (fetch), 2 (read), 4 (write) -/
  base : UInt64
  /-- the root table's entry: its address, the bits the walk depends on, their values -/
  ra   : UInt64
  rm   : UInt64
  re   : UInt64
  /-- the leaf PTE: its address and value -/
  la   : UInt64
  lv   : UInt64
  deriving Inhabited

/-- No superpage kept: no address shifted right by 21 is all ones. -/
def spNone : Sp := ⟨noTag, 9, 0, 0, 0, 0, 0, 0, 0⟩

/-- The physical page base of an entry with its permission bits, as `paOf` computes them. -/
def baseOf (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.TLB_Entry) : UInt64 :=
  ⟨e.ppn.setWidth 64 <<< 12⟩ ||| (if hitOK a e .InstructionFetch (privF a) then 1 else 0) |||
    (if hitOK a e .Read (privD a) then 2 else 0) ||| (if hitOK a e .Write (privD a) then 4 else 0)

/-- The 4 KiB tag of a page number: sign-extended to 52 bits. -/
def tag4 (rv : BitVec 27) : UInt64 := ⟨(rv.signExtend 52).setWidth 64⟩

/-- The superpage of a 2 MiB entry. -/
def sp1 (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.TLB_Entry) : Sp :=
  let g := gOf e.pte
  { tag := tag4 (entVpn e) >>> 9, sh := 9, off := 0x1FFFFF, base := baseOf a e,
    ra := ⟨rootA a (entVpn e)⟩, rm := 0xFFFFFFFFFFFFFC0F ||| (if g then 0 else 0x20),
    re := ⟨(tblOf e).setWidth 64 <<< 10⟩ ||| 1 ||| (if !g && e.global then 0x20 else 0),
    la := ⟨e.pteAddr⟩, lv := ⟨e.pte⟩ }

/-- The superpage of a 1 GiB entry. -/
def sp2 (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.TLB_Entry) : Sp :=
  { tag := tag4 (entVpn e) >>> 18, sh := 18, off := 0x3FFFFFFF, base := baseOf a e,
    ra := ⟨e.pteAddr⟩, rm := 0, re := 0, la := ⟨e.pteAddr⟩, lv := ⟨e.pte⟩ }

/-- The software TLB's superpage, from Sail's slot 0. -/
def spOf (a : RV64_Arch_Model.Machine) : Sp :=
  match a.tlb[0] with
  | some e => if sp1OK a e then sp1 a e else if sp2OK a e then sp2 a e else spNone
  | none => spNone

/-! ## The lookup -/

/-- The double word at `a`, which is 8-aligned (all eight bytes in one page). -/
@[inline] def rd64 (pages : Pages) (a : UInt32) : UInt64 :=
  let i := (a >>> 12).toUSize
  if h : i < pages.usize then
    let p := pages.uget i (ar_lt h)
    let o := (a &&& 0xFFF).toUSize
    (pget p o).toUInt64 ||| ((pget p (o + 1)).toUInt64 <<< 8) ||| ((pget p (o + 2)).toUInt64 <<< 16) |||
      ((pget p (o + 3)).toUInt64 <<< 24) ||| ((pget p (o + 4)).toUInt64 <<< 32) |||
      ((pget p (o + 5)).toUInt64 <<< 40) ||| ((pget p (o + 6)).toUInt64 <<< 48) |||
      ((pget p (o + 7)).toUInt64 <<< 56)
  else 0

/-- The lookup of `va` in the 4 KiB table alone, for the permission bit `bit`: its physical address on a hit, 0 on a
miss. It reads no memory, so its result holds as long as `K` does: the block dispatch translates with it, since it
keeps a translation for the run of blocks that follows (`xlF4`). -/
@[inline] def look4 (tags pas : Vector UInt64 64) (bit va : UInt64) : UInt64 :=
  let t := va >>> 12
  if tags.uget (slot va) (slot_lt va) == t then
    let e := pas.uget (slot va) (slot_lt va)
    if e &&& bit != 0 then (e &&& 0xFFFFFFFFFFFFF000) ||| (va &&& 0xFFF) else 0
  else 0

/-- The superpage's lookup of `va` for the permission bit `bit`: in the superpage, the bit set, and both PTEs in the
pages as the entry needs them; then the base with the offset, else 0. Not inlined: it runs only on a miss of the
4 KiB table. -/
@[noinline] def lookSP (s : Sp) (pages : Pages) (bit va : UInt64) : UInt64 :=
  if (va >>> 12) >>> s.sh == s.tag && s.base &&& bit != 0 && rd64 pages s.ra.toUInt32 &&& s.rm == s.re &&
      rd64 pages s.la.toUInt32 == s.lv then
    let o := s.off ||| 0xFFF
    (s.base &&& ~~~o) ||| (va &&& o)
  else 0

/-- The lookup of `va` for the permission bit `bit` (1 fetch, 2 read, 4 write): its physical address on a hit, 0 on
a miss. A tag hit in the 4 KiB table uses that entry; a tag miss, the superpage. -/
@[inline] def look (tags pas : Vector UInt64 64) (sp : Sp) (pages : Pages) (bit va : UInt64) : UInt64 :=
  let t := va >>> 12
  if tags.uget (slot va) (slot_lt va) == t then
    let e := pas.uget (slot va) (slot_lt va)
    if e &&& bit != 0 then (e &&& 0xFFFFFFFFFFFFF000) ||| (va &&& 0xFFF) else 0
  else lookSP sp pages bit va

end LIFTRV64Sail.Fast_Engine
