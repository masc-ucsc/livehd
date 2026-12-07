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
- the proof form, `viewMem`, is `Arch_Model`'s memory (`LIFT.Mem`): the byte at each address below 2^32
  from its page, and 0 at and above 2^32 (`Arch_Model` never reads or writes there).

The proofs (`Fast_Arch_Proof/ArchFast.lean`) relate the two.
-/
import LIFT.Mem

namespace LIFTRVSail.Fast_Engine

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

/-! ## The proof form -/

/-- The byte at address `a` (below 2^32), from its page. -/
def byteAt (pages : Pages) (a : Nat) : UInt8 :=
  if h : a / 4096 < pages.size then
    let p := pages[a / 4096]
    if h2 : a % 4096 < p.size then p[a % 4096] else 0
  else 0

/-- The memory as `Arch_Model` sees it: the pages below 2^32, zero above. -/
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

end LIFTRVSail.Fast_Engine
