/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `cached`: `Fast_Engine` with a decode cache (milestone M5b)

The engine `cached` runs `Fast_Engine`'s state (`Fast_Engine.M`) with `Fast_Engine`'s guards, arms, slow path and end of a
step, and two changes to the loop:

- **A decode cache.** `DC` keeps, for each word of RAM that a fast step has run, `fastDecode`'s
  result for it: a table of RAM pages (entry `i` is the page at `0x80000000 + 4096 * i`), each page
  an array of 1024 decoded instructions (`#[]`: none yet), `.slow` meaning no entry. A step looks up
  its pc (`cget`): a hit runs the arm straight away, with no fetch from the pages and no decode; a
  miss (`missC`) fetches and decodes as `Fast_Engine` does and records the result (`cset`). The table grows
  only as far as the highest page of code (one entry when the code is in RAM's first page), and a
  fresh cache is `#[]`, so a run of one step costs one small fill.
- **Invalidation.** A store on the fast path drops the entry of the word it writes, when that word
  has one (`cinval`; the M0 workloads keep their data in the code's page, so dropping a whole page
  would refill it after nearly every store). Every step on the slow path (FENCE.I, CSR writes such
  as `misa`, traps, interrupts, devices, the slow path's own stores) drops the whole cache.
- **HTIF's `done` is tested only after a slow step** (and once at the start): a fast step never
  changes `k`, so it cannot change `done` (`Cached_Engine/Sound.lean`: `stepF_next_k`). `minc` is not
  hoisted: after a slow step it is `Arch_Model`'s value, which a write of `minstret` clears.

The cache lives inside one run (`run` starts it empty), so the engine's state, load, view and commit
line are `fast`'s. The proof that `run` is `Fast_Engine.run`, by a simulation under `CacheOK` (every entry is
`fastDecode` of the word now at its pc): `Cached_Engine/Sound.lean`.
-/
import LIFTRVSail.Fast_Engine.Step

namespace LIFTRVSail.Cached_Engine

open LIFT LIFTRV LIFTRVSail.Fast_Engine

/-! ## The cache -/

/-- The decode cache: entry `j` of array `i` is the decoded instruction (`fastDecode`) of the RAM
word at `0x80000000 + 4096 * i + 4 * j`; an array is `#[]` until its page has an entry, then 1024
entries; `.slow` is no entry. -/
abbrev DC := Array (Array DI)

/-- The table entry of the page of `a`: RAM's pages are 0 .. 2^19 - 1; the others are larger than
any table (they are never filled). -/
@[inline] def pageIdx (a : UInt32) : USize := ((a >>> 12) - 0x80000).toUSize

/-- The entry of the word of `a` in its page's array. -/
@[inline] def slotIdx (a : UInt32) : USize := ((a >>> 2) &&& 1023).toUSize

/-- The entry of the word of `a` (`.slow`: none). -/
@[inline] def cget (c : DC) (a : UInt32) : DI :=
  let i := pageIdx a
  if h : i < c.usize then
    let p := c.uget i (ar_lt h)
    let j := slotIdx a
    if h2 : j < p.usize then p.uget j (ar_lt h2) else .slow
  else .slow

/-- The table grown to hold page entry `i`, for a RAM page (`i < 2^19`) beyond its end. -/
@[inline] def grow (c : DC) (i : USize) : DC :=
  if c.size ≤ i.toNat ∧ i.toNat < 0x80000 then c ++ Array.replicate (i.toNat + 1 - c.size) #[] else c

/-- Page entry `i` replaced by `f` of its array: the array is taken out of the table first (so it is
not shared and `f` changes it in place), as `Fast_Engine.modPage` does with a page of memory. -/
@[inline] def modTable (c : DC) (i : USize) (f : Array DI → Array DI) : DC :=
  if h : i < c.usize then
    let p := c.uget i (ar_lt h)
    let c := c.uset i #[] (ar_lt h)
    if h2 : i < c.usize then c.uset i (f p) (ar_lt h2) else c
  else c

/-- A page's array with entry `j` set to `d` (made first, 1024 entries with none, if missing). -/
@[inline] def fillSlot (p : Array DI) (j : USize) (d : DI) : Array DI :=
  let p := if p.size = 1024 then p else Array.replicate 1024 DI.slow
  if h : j < p.usize then p.uset j d (ar_lt h) else p

/-- A page's array with entry `j` dropped. -/
@[inline] def clearSlot (p : Array DI) (j : USize) : Array DI :=
  if h : j < p.usize then p.uset j DI.slow (ar_lt h) else p

/-- Record `d` as the entry of the word of `a` (the table grown, and the page's array made, when
needed). -/
@[noinline] def cset (c : DC) (a : UInt32) (d : DI) : DC :=
  modTable (grow c (pageIdx a)) (pageIdx a) fun p => fillSlot p (slotIdx a) d

/-- Drop the entry of the word of `a`. -/
@[noinline] def cclear (c : DC) (a : UInt32) : DC :=
  modTable c (pageIdx a) fun p => clearSlot p (slotIdx a)

/-- After a store at `a` (whose bytes lie in the word of `a`): drop that word's entry, when it has
one. A store to a word that was never run, the common case, changes nothing. -/
@[inline] def cinval (c : DC) (a : UInt32) : DC :=
  match cget c a with
  | .slow => c
  | _ => cclear c a

/-! ## A step -/

/-- The result of a step: a fast step (`next`, with the cache; `k` is unchanged, so the loop keeps
its own), or the slow path's result (`slow`; the loop drops the cache). -/
inductive RC where
  | next (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
      (mip : UInt32) (minc cnt : Bool)
  | slow (r : R)

/-- `Fast_Engine.fin` (Sail's `minstret` update, then every second step the clock tick), with the cache. -/
@[inline] def finC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (cnt : Bool) (k : K) : RC :=
  let minc := k.mcountinhibit &&& 4 == 0
  let minstret := if minc then minstret + 1 else minstret
  if cnt then
    let mcycle := if k.mcountinhibit &&& 1 == 0 then mcycle + 1 else mcycle
    let mtime := mtime + 1
    let mip := if k.mtimecmp ≤ mtime then mip ||| 0x80 else mip &&& 0xFFFFFF7F
    .next pc x pages c minstret mcycle mtime mip minc false
  else .next pc x pages c minstret mcycle mtime mip minc true

/-- `Fast_Engine.stepF`'s arms on the decoded instruction `d`, with the cache: the same code, `finC` for
`fin`, the slow path's result wrapped in `slow`, a store dropping the entry of the word it writes
(`cinval`), and the arm `.slow` (no entry, or a word `fastDecode` does not know) `miss ()`. -/
@[inline] def execC (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (miss : Unit → RC) : RC :=
    let nx := pc + 4
    let r (v : UInt32) (rd : UInt32) : RC := finC nx (rset x rd v) pages c minstret mcycle mtime mip cnt k
    let go (t : UInt32) : RC :=
      if jumpOK k t then finC t x pages c minstret mcycle mtime mip cnt k
      else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    match d with
    | .lui rd imm => r imm rd
    | .auipc rd imm => r (pc + imm) rd
    | .jal rd imm =>
      let t := pc + imm
      if jumpOK k t then finC t (rset x rd nx) pages c minstret mcycle mtime mip cnt k
      else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .jalr rd rs1 imm =>
      let t := (rget x rs1 + imm) &&& 0xFFFFFFFE
      if jumpOK k t then finC t (rset x rd nx) pages c minstret mcycle mtime mip cnt k
      else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .beq a b imm => if rget x a == rget x b then go (pc + imm) else finC nx x pages c minstret mcycle mtime mip cnt k
    | .bne a b imm => if rget x a != rget x b then go (pc + imm) else finC nx x pages c minstret mcycle mtime mip cnt k
    | .blt a b imm => if slt32 (rget x a) (rget x b) then go (pc + imm) else finC nx x pages c minstret mcycle mtime mip cnt k
    | .bge a b imm => if slt32 (rget x a) (rget x b) then finC nx x pages c minstret mcycle mtime mip cnt k else go (pc + imm)
    | .bltu a b imm => if rget x a < rget x b then go (pc + imm) else finC nx x pages c minstret mcycle mtime mip cnt k
    | .bgeu a b imm => if rget x a < rget x b then finC nx x pages c minstret mcycle mtime mip cnt k else go (pc + imm)
    | .lb rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then r (sext8 (rd8 pages ea)) rd else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .lh rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then r (sext16 (rd16 pages ea)) rd else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .lw rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then r (rd32 pages ea) rd else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .lbu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then r (rd8 pages ea).toUInt32 rd else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .lhu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then r (rd16 pages ea).toUInt32 rd else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .sb a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then finC nx x (wr8 pages ea (rget x b).toUInt8) (cinval c ea) minstret mcycle mtime mip cnt k
      else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .sh a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then finC nx x (wr16 pages ea (rget x b)) (cinval c ea) minstret mcycle mtime mip cnt k
      else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .sw a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then finC nx x (wr32 pages ea (rget x b)) (cinval c ea) minstret mcycle mtime mip cnt k
      else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
    | .addi rd a imm => r (rget x a + imm) rd
    | .slti rd a imm => r (if slt32 (rget x a) imm then 1 else 0) rd
    | .sltiu rd a imm => r (if rget x a < imm then 1 else 0) rd
    | .xori rd a imm => r (rget x a ^^^ imm) rd
    | .ori rd a imm => r (rget x a ||| imm) rd
    | .andi rd a imm => r (rget x a &&& imm) rd
    | .slli rd a sh => r (rget x a <<< sh) rd
    | .srli rd a sh => r (rget x a >>> sh) rd
    | .srai rd a sh => r (sra32 (rget x a) sh) rd
    | .add rd a b => r (rget x a + rget x b) rd
    | .sub rd a b => r (rget x a - rget x b) rd
    | .sll rd a b => r (rget x a <<< rget x b) rd
    | .slt rd a b => r (if slt32 (rget x a) (rget x b) then 1 else 0) rd
    | .sltu rd a b => r (if rget x a < rget x b then 1 else 0) rd
    | .xor rd a b => r (rget x a ^^^ rget x b) rd
    | .srl rd a b => r (rget x a >>> rget x b) rd
    | .sra rd a b => r (sra32 (rget x a) (rget x b)) rd
    | .or rd a b => r (rget x a ||| rget x b) rd
    | .and rd a b => r (rget x a &&& rget x b) rd
    | .mul rd a b => r (rget x a * rget x b) rd
    | .mulh rd a b => r (mulh32 (rget x a) (rget x b)) rd
    | .mulhsu rd a b => r (mulhsu32 (rget x a) (rget x b)) rd
    | .mulhu rd a b => r (mulhu32 (rget x a) (rget x b)) rd
    | .div rd a b => r (div32 (rget x a) (rget x b)) rd
    | .divu rd a b => r (divu32 (rget x a) (rget x b)) rd
    | .rem rd a b => r (rem32 (rget x a) (rget x b)) rd
    | .remu rd a b => r (remu32 (rget x a) (rget x b)) rd
    | .fence => finC nx x pages c minstret mcycle mtime mip cnt k
    | .slow => miss ()

/-- A miss: fetch and decode as `Fast_Engine` does (`rd32`, `fastDecode`), record the result, and run it;
the slow path when `fastDecode` does not know the word. -/
@[noinline] def missC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : RC :=
  let d := fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0)
  execC d pc x pages (cset c pc d) minstret mcycle mtime mip minc cnt k
    (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))

/-- One step: `Fast_Engine`'s guards; then the cached instruction, or on a miss `missC`; else the slow path. -/
@[inline] def stepC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : RC :=
  if noIrq mip k && ramOK k pc 3 then
    execC (cget c pc) pc x pages c minstret mcycle mtime mip minc cnt k
      (fun _ => missC pc x pages c minstret mcycle mtime mip minc cnt k)
  else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)

/-! ## The run loop -/

/-- At most `n` steps, with the cache `c`; `done` is not tested here before a step (the caller has
tested it, and a fast step keeps `k`). After a slow step: stop when HTIF is done (and a step is left),
else go on with the cache dropped. Returns `Fast_Engine.loop`'s result. -/
def loopC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    match stepC pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt => loopC pc x pages c minstret mcycle mtime mip minc cnt k n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n)
      else loopC pc x pages #[] minstret mcycle mtime mip minc cnt k n
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1)

/-- At most `n` steps from `m`, with an empty cache: `done` tested once here, then `loopC`. -/
@[noinline] def run (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n)
  else loopC m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path (`lift_run stats`). -/
def loopCStats (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (slow : Nat) : Nat → M × Fast_Engine.Stop × Nat × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    match stepC pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt =>
      loopCStats pc x pages c minstret mcycle mtime mip minc cnt k slow n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n, slow + 1)
      else loopCStats pc x pages #[] minstret mcycle mtime mip minc cnt k (slow + 1) n
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1, slow)

/-- `run`, counting the steps of the slow path. -/
@[noinline] def runStats (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n, 0)
  else loopCStats m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRVSail.Cached_Engine
