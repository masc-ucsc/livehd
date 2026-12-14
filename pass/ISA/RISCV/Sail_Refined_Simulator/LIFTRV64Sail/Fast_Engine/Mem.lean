/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine`: double-word accesses and the RAM check

RV64's `Fast_Engine` keeps memory in RV32's pages (`LIFTRV32Sail/Fast_Engine/Mem.lean`: 2^20 pages of 4 KiB, the
32-bit physical space) and reads and writes bytes, half-words and words with RV32's `rd8`, `rd16`, `rd32`, `wr8`,
`wr16`, `wr32`. This module adds the double-word forms in their style:
- `rd64`: the double word at an 8-aligned address (all eight bytes in one page), little-endian;
- `wr64`: write a double word at an 8-aligned address; the page is taken out of the array first, so it is not
  shared and is changed in place.

Each byte is tested against its page's size, as in RV32's plain forms. RV32's forms with one bound check per access
(`rd32F`, `wr32F`, by `@[csimp]`) have no double-word counterpart yet.

`ramOK h pa mask`: the access at the physical address `pa`, aligned to `mask + 1` (up to 8 bytes), is a plain RAM
access: aligned, inside RAM (`[0x80000000, 2^32)`, so its bytes are in the pages), and outside the HTIF window
(`pa + 8 < hlo` or `pa ≥ hhi`, the bounds of Sail's `within_htif_writable`; the CLINT and the ROM are below RAM).

Nothing is proved here yet.
-/
import LIFTRV64Sail.Fast_Engine.State

namespace LIFTRV64Sail.Fast_Engine

open LIFTRV32Sail.Fast_Engine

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

/-- Write the double word `v` at `a`, which is 8-aligned. -/
@[inline] def wr64 (pages : Pages) (a : UInt32) (v : UInt64) : Pages :=
  let o := (a &&& 0xFFF).toUSize
  modPage pages (a >>> 12).toUSize fun p =>
    pset (pset (pset (pset (pset (pset (pset (pset p o v.toUInt8) (o + 1) (v >>> 8).toUInt8)
      (o + 2) (v >>> 16).toUInt8) (o + 3) (v >>> 24).toUInt8) (o + 4) (v >>> 32).toUInt8)
      (o + 5) (v >>> 40).toUInt8) (o + 6) (v >>> 48).toUInt8) (o + 7) (v >>> 56).toUInt8

/-- A plain RAM access of up to 8 bytes at the physical address `pa`, aligned to `mask + 1`: aligned, in RAM, outside
the HTIF window. -/
@[inline] def ramOK (h : Hot) (pa mask : UInt64) : Bool :=
  pa &&& mask == 0 && pa ≥ 0x80000000 && pa < 0x100000000 && (pa + 8 < h.hlo || pa ≥ h.hhi)

end LIFTRV64Sail.Fast_Engine
