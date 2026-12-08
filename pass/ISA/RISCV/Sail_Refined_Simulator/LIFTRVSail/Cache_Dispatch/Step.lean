/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the cache dispatch (a decode cache, milestone M5b), for any instruction code

The dispatch of the engines `fast+cache` (M5b's `cached`) and `generated+cache`: `Fast_Engine`'s state (`Fast_Engine.M`),
`Fast_Engine`'s guards and slow path, the code's arms (`Instruction_Code.execOf code`), and two changes to the loop:

- **A decode cache.** `DC code` keeps, for each word of RAM that a fast step has run, the code's decoded
  instruction for it: a table of RAM pages (entry `i` is the page at `0x80000000 + 4096 * i`), each page
  an array of 1024 decoded instructions (`#[]`: none yet), `unknownOf code` meaning no entry. A step looks up
  its pc (`cget`): a hit runs the code's arm straight away, with no fetch from the pages and no decode; a
  miss (`missC`) fetches and decodes as the code's step does and records the result (`cset`). The table
  grows only as far as the highest page of code, and a fresh cache is `#[]`.
- **Invalidation.** A store on the fast path drops the entry of the word it writes, when that word has
  one (`cinval`). Every step on the slow path drops the whole cache.
- **HTIF's `done` is tested only after a slow step** (and once at the start): a fast step never changes
  `k` (`Step_Dispatch.stepOf_next_k`).

Every function takes the code knob; the loops are `@[specialize code]` and everything else `@[inline]`,
so each engine's loop is compiled for its code alone (`Instruction_Code/Code_Knob.lean`).

**How the ends of a step are compiled.** The compiler (LCNF) makes a lambda handed to the arms one local
function, and the arms that call it share it as one join point; it expands a partial application of a
global `@[inline]` function (`finNext …`) at each call instead. M5b's hand-written arms each had their own
`finC` for a branch's fall-through, FENCE and a taken branch; with one shared end (G4) the C compiler
allocated registers worse along every arm's path (`fast+cache` 4% slower on `sort`). So `stepC` hands the
arms `next` and `jump` as `finNext` and `finJump`: an end per arm that ends so, as M5b's. The other ends
stay lambdas: copies of the stores' and JAL's/JALR's ends measured slower on M0's workloads. The cache lives
inside one run (`run` starts it empty), so the engine's state, load, view and commit line are `fast`'s.
The proof that `run code` is the step dispatch's run, by a simulation under `CacheOK`, for every code with
the contract: `Cache_Dispatch/Sound.lean`.
-/
import LIFTRVSail.Instruction_Code.Code_Knob

namespace LIFTRVSail.Cache_Dispatch

open LIFT LIFTRV LIFTRVSail.Fast_Engine LIFTRVSail.Instruction_Code

/-! ## The cache -/

/-- The decode cache: entry `j` of array `i` is the decoded instruction of the RAM word at
`0x80000000 + 4096 * i + 4 * j`; an array is `#[]` until its page has an entry, then 1024 entries;
`unknownOf code` is no entry. -/
abbrev DC (code : CodeKnob) := Array (Array (DecodedOf code))

/-- The table entry of the page of `a`: RAM's pages are 0 .. 2^19 - 1; the others are larger than
any table (they are never filled). -/
@[inline] def pageIdx (a : UInt32) : USize := ((a >>> 12) - 0x80000).toUSize

/-- The entry of the word of `a` in its page's array. -/
@[inline] def slotIdx (a : UInt32) : USize := ((a >>> 2) &&& 1023).toUSize

/-- The entry of the word of `a` (`unknownOf code`: none). -/
@[inline] def cget (code : CodeKnob) (c : DC code) (a : UInt32) : DecodedOf code :=
  let i := pageIdx a
  if h : i < c.usize then
    let p := c.uget i (ar_lt h)
    let j := slotIdx a
    if h2 : j < p.usize then p.uget j (ar_lt h2) else unknownOf code
  else unknownOf code

/-- The table grown to hold page entry `i`, for a RAM page (`i < 2^19`) beyond its end. -/
@[inline] def grow (code : CodeKnob) (c : DC code) (i : USize) : DC code :=
  if c.size ≤ i.toNat ∧ i.toNat < 0x80000 then c ++ Array.replicate (i.toNat + 1 - c.size) #[] else c

/-- Page entry `i` replaced by `f` of its array: the array is taken out of the table first (so it is
not shared and `f` changes it in place), as `Fast_Engine.modPage` does with a page of memory. -/
@[inline] def modTable (code : CodeKnob) (c : DC code) (i : USize) (f : Array (DecodedOf code) → Array (DecodedOf code)) :
    DC code :=
  if h : i < c.usize then
    let p := c.uget i (ar_lt h)
    let c := c.uset i #[] (ar_lt h)
    if h2 : i < c.usize then c.uset i (f p) (ar_lt h2) else c
  else c

/-- A page's array with entry `j` set to `d` (made first, 1024 entries with none, if missing). -/
@[inline] def fillSlot (code : CodeKnob) (p : Array (DecodedOf code)) (j : USize) (d : DecodedOf code) :
    Array (DecodedOf code) :=
  let p := if p.size = 1024 then p else Array.replicate 1024 (unknownOf code)
  if h : j < p.usize then p.uset j d (ar_lt h) else p

/-- A page's array with entry `j` dropped. -/
@[inline] def clearSlot (code : CodeKnob) (p : Array (DecodedOf code)) (j : USize) : Array (DecodedOf code) :=
  if h : j < p.usize then p.uset j (unknownOf code) (ar_lt h) else p

/-- Record `d` as the entry of the word of `a` (the table grown, and the page's array made, when
needed). -/
@[noinline, specialize code] def cset (code : CodeKnob) (c : DC code) (a : UInt32) (d : DecodedOf code) : DC code :=
  modTable code (grow code c (pageIdx a)) (pageIdx a) fun p => fillSlot code p (slotIdx a) d

/-- Drop the entry of the word of `a`. -/
@[noinline, specialize code] def cclear (code : CodeKnob) (c : DC code) (a : UInt32) : DC code :=
  modTable code c (pageIdx a) fun p => clearSlot code p (slotIdx a)

/-- After a store at `a` (whose bytes lie in the word of `a`): drop that word's entry, when it has
one. A store to a word that was never run, the common case, changes nothing. -/
@[inline] def cinval (code : CodeKnob) (c : DC code) (a : UInt32) : DC code :=
  if isUnknownOf code (cget code c a) then c else cclear code c a

/-! ## A step -/

/-- The result of a step: a fast step (`next`, with the cache; `k` is unchanged, so the loop keeps
its own), or the slow path's result (`slow`; the loop drops the cache). -/
inductive RC (code : CodeKnob) where
  | next (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code) (minstret mcycle mtime : UInt64)
      (mip : UInt32) (minc cnt : Bool)
  | slow (r : R)

/-- `Fast_Engine.fin` (Sail's `minstret` update, then every second step the clock tick), with the cache. -/
@[inline] def finC (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (cnt : Bool) (k : K) : RC code :=
  let minc := k.mcountinhibit &&& 4 == 0
  let minstret := if minc then minstret + 1 else minstret
  if cnt then
    let mcycle := if k.mcountinhibit &&& 1 == 0 then mcycle + 1 else mcycle
    let mtime := mtime + 1
    let mip := if k.mtimecmp ≤ mtime then mip ||| 0x80 else mip &&& 0xFFFFFF7F
    .next pc x pages c minstret mcycle mtime mip minc false
  else .next pc x pages c minstret mcycle mtime mip minc true

/-- `finC` after an instruction that retires at `pc + 4` and changes nothing else (a branch not taken,
FENCE): the arms' `next` in `stepC`, a function of `()` that the compiler expands in each arm that calls it
(see the module's header). -/
@[inline] def finNext (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (cnt : Bool) (k : K) (_ : Unit) : RC code :=
  finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k

/-- `finC` after a taken branch to `t`: the arms' `jump` in `stepC`, expanded in each arm that calls it. -/
@[inline] def finJump (code : CodeKnob) (x : Array UInt32) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (cnt : Bool) (k : K) (t : UInt32) : RC code :=
  finC code t x pages c minstret mcycle mtime mip cnt k

/-- A miss: fetch and decode as the code's step does (`rd32`, `decodeOf code`), record the result, and
run it; the slow path when the decoder does not know the word. -/
@[noinline, specialize code] def missC (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages)
    (c : DC code) (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) : RC code :=
  let d := decodeOf code (rd32 pages pc) k
  let c := cset code c pc d
  execOf code d pc x pages k
    (fun _ => finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k)
    (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
    (fun t => finC code t x pages c minstret mcycle mtime mip cnt k)
    (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
    (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
    (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))
    (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))

/-- One step: `Fast_Engine`'s guards; then the cached instruction, or on a miss `missC`; else the slow path.
The code's arms with the cache's ends of a step: `finC` for `fin` (for `next` and `jump` as `finNext` and
`finJump`, which the compiler copies into each arm: see the module's header), a store dropping the entry
of the word it writes (`cinval`), the slow path's result wrapped in `slow`. -/
@[inline] def stepC (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) : RC code :=
  if noIrq mip k && ramOK k pc 3 then
    execOf code (cget code c pc) pc x pages k
      (finNext code pc x pages c minstret mcycle mtime mip cnt k)
      (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
      (finJump code x pages c minstret mcycle mtime mip cnt k)
      (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
      (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
      (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))
      (fun _ => missC code pc x pages c minstret mcycle mtime mip minc cnt k)
  else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)

/-! ## The run loop -/

/-- At most `n` steps, with the cache `c`; `done` is not tested here before a step (the caller has
tested it, and a fast step keeps `k`). After a slow step: stop when HTIF is done (and a step is left),
else go on with the cache dropped. Returns `Fast_Engine.loop`'s result. -/
@[specialize code] def loopC (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    match stepC code pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt => loopC code pc x pages c minstret mcycle mtime mip minc cnt k n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n)
      else loopC code pc x pages #[] minstret mcycle mtime mip minc cnt k n
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1)

/-- At most `n` steps from `m`, with an empty cache: `done` tested once here, then `loopC`. -/
@[inline] def run (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n)
  else loopC code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path (`lift_run stats`). -/
@[specialize code] def loopCStats (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (slow : Nat) :
    Nat → M × Fast_Engine.Stop × Nat × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    match stepC code pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt =>
      loopCStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n, slow + 1)
      else loopCStats code pc x pages #[] minstret mcycle mtime mip minc cnt k (slow + 1) n
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1, slow)

/-- `run`, counting the steps of the slow path. -/
@[inline] def runStats (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n, 0)
  else loopCStats code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRVSail.Cache_Dispatch
