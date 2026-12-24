/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine`: memory in pages

`Fast_Engine` keeps memory as 2^20 pages of 4 KiB, one per page of the 32-bit address space, in an
`Array ByteArray`. A page that was never written is the empty `ByteArray` and reads as zeros; the
first write to it makes it a page of 4096 bytes. Only the 4 MiB array of page pointers exists from
the start, so the 2 GiB of RAM in Sail's memory map cost nothing until they are used.

Two forms of each access:
- the fast form (`rd8`, `rd32`, `wr32`, ...) indexes with `USize` and `uget`/`uset`, with no `Nat`;
  a write takes its page out of the array first, so the page is not shared and is changed in place;
- the proof form, `viewMem`, is `RV32_Arch_Model`'s memory (`LIFT.Mem`): the byte at each address below 2^32
  from its page, and 0 at and above 2^32 (`RV32_Arch_Model` never reads or writes there).

The proofs (`Fast_Arch_Proof/ArchFast.lean`) relate the two.

The compiled code runs two forms that are faster still (G4's speed passes): `rd16F` and `rd32F` test once that
the read's last byte is in the page and keep the page borrowed (no reference count changes: the refcount-free
fetch), and `wr16F` and `wr32F` test once that the write's last byte is in the page (check hoisting). Each is
equal to its plain form by a `@[csimp]` theorem (`rd16_eq_rd16F`, `rd32_eq_rd32F`, `wr16_eq_wr16F`,
`wr32_eq_wr32F`), so the compiler uses it everywhere and every theorem about the plain form holds of the code.
-/
import LIFT.Mem

namespace LIFTRV32Sail.Fast_Engine

theorem ba_lt {a : ByteArray} {i : USize} (h : i < a.usize) : i.toNat < a.size := by
  have h1 := USize.lt_iff_toNat_lt.mp h
  simp only [ByteArray.usize, Nat.toUSize] at h1
  exact Nat.lt_of_lt_of_le h1 (Nat.mod_le _ _)

theorem ar_lt {α} {a : Array α} {i : USize} (h : i < a.usize) : i.toNat < a.size := by
  have h1 := USize.lt_iff_toNat_lt.mp h
  simp only [Array.usize, Nat.toUSize] at h1
  exact Nat.lt_of_lt_of_le h1 (Nat.mod_le _ _)

/-- The memory: page `i` holds the bytes `i * 4096 .. i * 4096 + 4095`. -/
abbrev Pages := Array ByteArray

/-- The number of 4 KiB pages in the 32-bit address space. -/
def nPages : Nat := 1048576

/-- A page of zeros, the start of a page's first write. -/
def zeroPage : ByteArray := ⟨Array.replicate 4096 0⟩

/-- Every page empty: every byte reads 0. -/
def emptyPages : Pages := Array.replicate nPages ByteArray.empty

/-! ## The fast form -/

/-- Byte `o` of page `p` (0 outside the page). -/
@[inline] def pget (p : ByteArray) (o : USize) : UInt8 :=
  if h : o < p.usize then p.uget o (ba_lt h) else 0

/-- The byte at `a`. -/
@[inline] def rd8 (pages : Pages) (a : UInt32) : UInt8 :=
  let i := (a >>> 12).toUSize
  if h : i < pages.usize then
    let p := pages.uget i (ar_lt h)
    pget p (a &&& 0xFFF).toUSize
  else 0

/-- The half-word at `a`, which is 2-aligned (both bytes in one page). -/
@[inline] def rd16 (pages : Pages) (a : UInt32) : UInt16 :=
  let i := (a >>> 12).toUSize
  if h : i < pages.usize then
    let p := pages.uget i (ar_lt h)
    let o := (a &&& 0xFFF).toUSize
    (pget p o).toUInt16 ||| ((pget p (o + 1)).toUInt16 <<< 8)
  else 0

/-- The word at `a`, which is 4-aligned (all four bytes in one page). -/
@[inline] def rd32 (pages : Pages) (a : UInt32) : UInt32 :=
  let i := (a >>> 12).toUSize
  if h : i < pages.usize then
    let p := pages.uget i (ar_lt h)
    let o := (a &&& 0xFFF).toUSize
    (pget p o).toUInt32 ||| ((pget p (o + 1)).toUInt32 <<< 8) ||| ((pget p (o + 2)).toUInt32 <<< 16) |||
      ((pget p (o + 3)).toUInt32 <<< 24)
  else 0

/-- Byte `o` of page `p` set to `v`, when `o` is inside the page. -/
@[inline] def pset (p : ByteArray) (o : USize) (v : UInt8) : ByteArray :=
  if h : o < p.usize then p.uset o v (ba_lt h) else p

/-- Page `i` replaced by `f` of itself: the page is taken out first (so it is not shared), and a
page never written starts as zeros. -/
@[inline] def modPage (pages : Pages) (i : USize) (f : ByteArray → ByteArray) : Pages :=
  if h : i < pages.usize then
    let p := pages.uget i (ar_lt h)
    let pages := pages.uset i ByteArray.empty (ar_lt h)
    let p := if p.size == 4096 then p else zeroPage
    if h2 : i < pages.usize then pages.uset i (f p) (ar_lt h2) else pages
  else pages

/-- Write the byte `v` at `a`. -/
@[inline] def wr8 (pages : Pages) (a : UInt32) (v : UInt8) : Pages :=
  let o := (a &&& 0xFFF).toUSize
  modPage pages (a >>> 12).toUSize fun p => pset p o v

/-- Write the low half-word of `v` at `a`, which is 2-aligned. -/
@[inline] def wr16 (pages : Pages) (a : UInt32) (v : UInt32) : Pages :=
  let o := (a &&& 0xFFF).toUSize
  modPage pages (a >>> 12).toUSize fun p => pset (pset p o v.toUInt8) (o + 1) (v >>> 8).toUInt8

/-- Write the word `v` at `a`, which is 4-aligned. -/
@[inline] def wr32 (pages : Pages) (a : UInt32) (v : UInt32) : Pages :=
  let o := (a &&& 0xFFF).toUSize
  modPage pages (a >>> 12).toUSize fun p =>
    pset (pset (pset (pset p o v.toUInt8) (o + 1) (v >>> 8).toUInt8) (o + 2) (v >>> 16).toUInt8)
      (o + 3) (v >>> 24).toUInt8

/-! ## One bound check per access (G4) -/

/-- The offset of `a` in its page is at most 4095. -/
theorem pageOff_le (a : UInt32) : ((a &&& 0xFFF).toUSize).toNat ≤ 4095 := by
  rw [UInt32.toNat_toUSize, UInt32.toNat_and]
  exact Nat.le_trans Nat.and_le_right (by decide)

theorem usize_ofNat_lit (d : Nat) (h : d < 2 ^ 32) : (USize.ofNat d).toNat = d := USize.toNat_ofNat_of_lt_32 h

/-- An offset `o ≤ 4095` plus `k ≤ 3` does not wrap around. -/
theorem pageOff_add (o : USize) (ho : o.toNat ≤ 4095) (k : Nat) (hk : k ≤ 3) :
    (o + USize.ofNat k).toNat = o.toNat + k := by
  have hs : 2 ^ 32 ≤ 2 ^ System.Platform.numBits := USize.size_eq_two_pow ▸ USize.le_size
  rw [USize.toNat_add, usize_ofNat_lit k (by omega), Nat.mod_eq_of_lt (by omega)]

theorem lt_of_add1 {o n : USize} (ho : o.toNat ≤ 4095) (h : o + 1 < n) : o < n := by
  have := pageOff_add o ho 1 (by decide)
  rw [USize.lt_iff_toNat_lt] at h ⊢
  change (o + USize.ofNat 1).toNat < n.toNat at h
  omega

theorem lt_of_add3 {o n : USize} (ho : o.toNat ≤ 4095) (h : o + 3 < n) : o < n := by
  have := pageOff_add o ho 3 (by decide)
  rw [USize.lt_iff_toNat_lt] at h ⊢
  change (o + USize.ofNat 3).toNat < n.toNat at h
  omega

theorem add1_of_add3 {o n : USize} (ho : o.toNat ≤ 4095) (h : o + 3 < n) : o + 1 < n := by
  have h1 := pageOff_add o ho 1 (by decide)
  have h3 := pageOff_add o ho 3 (by decide)
  rw [USize.lt_iff_toNat_lt] at h ⊢
  change (o + USize.ofNat 3).toNat < n.toNat at h
  change (o + USize.ofNat 1).toNat < n.toNat
  omega

theorem add2_of_add3 {o n : USize} (ho : o.toNat ≤ 4095) (h : o + 3 < n) : o + 2 < n := by
  have h2 := pageOff_add o ho 2 (by decide)
  have h3 := pageOff_add o ho 3 (by decide)
  rw [USize.lt_iff_toNat_lt] at h ⊢
  change (o + USize.ofNat 3).toNat < n.toNat at h
  change (o + USize.ofNat 2).toNat < n.toNat
  omega

/-! ## Reads with one bound check and the page borrowed (G4: the refcount-free fetch)

`rd16` and `rd32` read each byte with `pget`, which tests the byte's offset against the page's size. In
the C code the page goes from one test to the next through join points, which take it as an owned
reference, so its reference count goes up and back down at every read: at every instruction fetch of
the step dispatch (`fast`, `generated`), at every miss of the decode cache, and at every LH, LHU and LW.
`rd16F` and `rd32F` test once that the read's last byte is inside the page, then read the bytes with no
further test and pass the page nowhere, so it stays borrowed; when the test fails they are `rd16` and
`rd32`. They are equal to `rd16` and `rd32` (`rd16_eq_rd16F`, `rd32_eq_rd32F`, `@[csimp]`): every
engine's compiled code reads with them, and every theorem about `rd16` and `rd32` holds unchanged. -/

theorem pget_of_lt {p : ByteArray} {o : USize} (h : o < p.usize) : pget p o = p.uget o (ba_lt h) := by
  unfold pget; simp only [h, ↓reduceDIte]

/-- `rd16`, with one bound check for both bytes and the page borrowed. -/
@[inline] def rd16F (pages : Pages) (a : UInt32) : UInt16 :=
  let i := (a >>> 12).toUSize
  if h : i < pages.usize then
    let p := pages.uget i (ar_lt h)
    let o := (a &&& 0xFFF).toUSize
    if h1 : o + 1 < p.usize then
      (p.uget o (ba_lt (lt_of_add1 (pageOff_le a) h1))).toUInt16 ||| ((p.uget (o + 1) (ba_lt h1)).toUInt16 <<< 8)
    else (pget p o).toUInt16 ||| ((pget p (o + 1)).toUInt16 <<< 8)
  else 0

/-- `rd32`, with one bound check for its four bytes and the page borrowed. -/
@[inline] def rd32F (pages : Pages) (a : UInt32) : UInt32 :=
  let i := (a >>> 12).toUSize
  if h : i < pages.usize then
    let p := pages.uget i (ar_lt h)
    let o := (a &&& 0xFFF).toUSize
    if h3 : o + 3 < p.usize then
      (p.uget o (ba_lt (lt_of_add3 (pageOff_le a) h3))).toUInt32 |||
        ((p.uget (o + 1) (ba_lt (add1_of_add3 (pageOff_le a) h3))).toUInt32 <<< 8) |||
        ((p.uget (o + 2) (ba_lt (add2_of_add3 (pageOff_le a) h3))).toUInt32 <<< 16) |||
        ((p.uget (o + 3) (ba_lt h3)).toUInt32 <<< 24)
    else
      (pget p o).toUInt32 ||| ((pget p (o + 1)).toUInt32 <<< 8) ||| ((pget p (o + 2)).toUInt32 <<< 16) |||
        ((pget p (o + 3)).toUInt32 <<< 24)
  else 0

/-- **`rd16` is `rd16F`**: the compiled code reads a half-word with `rd16F`. -/
@[csimp] theorem rd16_eq_rd16F : @rd16 = @rd16F := by
  funext pages a
  dsimp only [rd16, rd16F]
  split
  · split
    · next h1 => rw [pget_of_lt (lt_of_add1 (pageOff_le a) h1), pget_of_lt h1]
    · rfl
  · rfl

/-- **`rd32` is `rd32F`**: the compiled code reads a word with `rd32F`. -/
@[csimp] theorem rd32_eq_rd32F : @rd32 = @rd32F := by
  funext pages a
  dsimp only [rd32, rd32F]
  split
  · split
    · next h3 =>
      rw [pget_of_lt (lt_of_add3 (pageOff_le a) h3), pget_of_lt (add1_of_add3 (pageOff_le a) h3),
        pget_of_lt (add2_of_add3 (pageOff_le a) h3), pget_of_lt h3]
    · rfl
  · rfl


/-! ## Writes with one bound check (G4: check hoisting)

`wr16` and `wr32` set each byte with `pset`, which tests the byte's offset against the page's size, one
test per byte. `wr16F` and `wr32F` test once that the write's last byte is inside the page, then set the
bytes with no further test; when the test fails they are `wr16` and `wr32`. They are equal to `wr16` and
`wr32` (`wr16_eq_wr16F`, `wr32_eq_wr32F`, `@[csimp]`): every engine's compiled code writes with them, and
every theorem about `wr16` and `wr32` holds unchanged. -/

/-- Byte `o` of page `p` set to `v`, `o` inside the page. -/
@[inline] def upd (p : ByteArray) (o : USize) (v : UInt8) (h : o < p.usize) : ByteArray := p.uset o v (ba_lt h)

theorem usize_upd (p : ByteArray) (o : USize) (v : UInt8) (h : o < p.usize) : (upd p o v h).usize = p.usize := by
  cases p; simp [upd, ByteArray.uset, ByteArray.usize, ByteArray.size]

theorem pset_eq_upd {p : ByteArray} {o : USize} (h : o < p.usize) (v : UInt8) : pset p o v = upd p o v h := by
  unfold pset upd; simp only [h, ↓reduceDIte]

/-- The low half-word of `v` at offset `o` of page `p`: one bound check, then both bytes. -/
@[inline] def put16 (p : ByteArray) (o : USize) (ho : o.toNat ≤ 4095) (v : UInt32) : ByteArray :=
  if h1 : o + 1 < p.usize then
    upd (upd p o v.toUInt8 (lt_of_add1 ho h1)) (o + 1) (v >>> 8).toUInt8 (by rw [usize_upd]; exact h1)
  else pset (pset p o v.toUInt8) (o + 1) (v >>> 8).toUInt8

/-- The word `v` at offset `o` of page `p`: one bound check, then the four bytes. -/
@[inline] def put32 (p : ByteArray) (o : USize) (ho : o.toNat ≤ 4095) (v : UInt32) : ByteArray :=
  if h3 : o + 3 < p.usize then
    upd (upd (upd (upd p o v.toUInt8 (lt_of_add3 ho h3)) (o + 1) (v >>> 8).toUInt8
      (by rw [usize_upd]; exact add1_of_add3 ho h3)) (o + 2) (v >>> 16).toUInt8
      (by rw [usize_upd, usize_upd]; exact add2_of_add3 ho h3)) (o + 3) (v >>> 24).toUInt8
      (by rw [usize_upd, usize_upd, usize_upd]; exact h3)
  else pset (pset (pset (pset p o v.toUInt8) (o + 1) (v >>> 8).toUInt8) (o + 2) (v >>> 16).toUInt8) (o + 3) (v >>> 24).toUInt8

/-- `wr16`, with one bound check for both bytes. -/
@[inline] def wr16F (pages : Pages) (a : UInt32) (v : UInt32) : Pages :=
  modPage pages (a >>> 12).toUSize fun p => put16 p (a &&& 0xFFF).toUSize (pageOff_le a) v

/-- `wr32`, with one bound check for its four bytes. -/
@[inline] def wr32F (pages : Pages) (a : UInt32) (v : UInt32) : Pages :=
  modPage pages (a >>> 12).toUSize fun p => put32 p (a &&& 0xFFF).toUSize (pageOff_le a) v

theorem put16_eq (p : ByteArray) (o : USize) (ho : o.toNat ≤ 4095) (v : UInt32) :
    pset (pset p o v.toUInt8) (o + 1) (v >>> 8).toUInt8 = put16 p o ho v := by
  unfold put16
  split
  · next h1 => rw [pset_eq_upd (lt_of_add1 ho h1), pset_eq_upd (o := o + 1) (by rw [usize_upd]; exact h1)]
  · rfl

theorem put32_eq (p : ByteArray) (o : USize) (ho : o.toNat ≤ 4095) (v : UInt32) :
    pset (pset (pset (pset p o v.toUInt8) (o + 1) (v >>> 8).toUInt8) (o + 2) (v >>> 16).toUInt8) (o + 3)
      (v >>> 24).toUInt8 = put32 p o ho v := by
  unfold put32
  split
  · next h3 =>
    rw [pset_eq_upd (lt_of_add3 ho h3), pset_eq_upd (o := o + 1) (by rw [usize_upd]; exact add1_of_add3 ho h3),
      pset_eq_upd (o := o + 2) (by rw [usize_upd, usize_upd]; exact add2_of_add3 ho h3),
      pset_eq_upd (o := o + 3) (by rw [usize_upd, usize_upd, usize_upd]; exact h3)]
  · rfl

/-- **`wr16` is `wr16F`**: the compiled code writes a half-word with `wr16F`. -/
@[csimp] theorem wr16_eq_wr16F : @wr16 = @wr16F := by
  funext pages a v
  simp only [wr16, wr16F, put16_eq _ _ (pageOff_le a)]

/-- **`wr32` is `wr32F`**: the compiled code writes a word with `wr32F`. -/
@[csimp] theorem wr32_eq_wr32F : @wr32 = @wr32F := by
  funext pages a v
  simp only [wr32, wr32F, put32_eq _ _ (pageOff_le a)]

/-! ## The proof form -/

/-- The byte at address `a` (below 2^32), from its page. -/
def byteAt (pages : Pages) (a : Nat) : UInt8 :=
  if h : a / 4096 < pages.size then
    let p := pages[a / 4096]
    if h2 : a % 4096 < p.size then p[a % 4096] else 0
  else 0

/-- The memory as `RV32_Arch_Model` sees it: the pages below 2^32, zero above. -/
def viewMem (pages : Pages) : LIFT.Mem :=
  fun a => if a < 2 ^ 32 then (byteAt pages a).toBitVec else 0

/-! ## Loading -/

/-- Write the bytes `bs` from address `a`, one at a time; bytes at or above 2^32 are dropped. -/
def writeBytesFrom (pages : Pages) (a : Nat) (bs : ByteArray) (len : Nat) : Pages := Id.run do
  let mut p := pages
  for i in [0:len] do
    if a + i < 2 ^ 32 then
      let v : UInt8 := if h : i < bs.size then bs[i] else 0
      p := wr8 p (a + i).toUInt32 v
  return p

end LIFTRV32Sail.Fast_Engine
