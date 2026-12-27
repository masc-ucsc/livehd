/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the cache dispatch (a decode cache keyed by the physical pc), for any instruction code

RV32's `Cache_Dispatch/Step.lean` at RV64. The dispatch of the engines `fast+cache` and `generated+cache`:
`Fast_Engine`'s state (`Fast_Engine.M`), `Fast_Engine`'s guards and slow path, the code's arms
(`Instruction_Code.execOf code`), and two changes to the loop:

- **A decode cache keyed by the physical pc.** Every step translates its pc for a fetch (`xlF`: Bare, or a hit of
  the software TLB), and the guard `ramOK` puts the physical pc `ppc` in RAM, below 2^32. `DC code` keeps, for each
  word of RAM that a fast step has run, the code's decoded instruction for it, keyed by its physical address
  `ppc.toUInt32`: a table of RAM pages (entry `i` is the page at `0x80000000 + 4096 * i`), each page an array of
  1024 decoded instructions (`#[]`: none yet), `unknownOf code` meaning no entry. A step looks up its physical pc
  (`cget`): a hit runs the code's arm straight away, with no fetch from the pages and no decode; a miss (`missC`)
  fetches and decodes as the code's step does and records the result (`cset`). The table grows only as far as the
  highest page of code, and a fresh cache is `#[]`. Translation needs no rule of its own: every lookup translates
  first, and two virtual pages on one physical page share its entries.
- **Invalidation.** A store on the fast path changes only the bytes of the 8-byte-aligned physical word of its
  address (stores are at most 8 bytes, aligned), so it drops the entries of that word's two 4-byte slots, when they
  have one (`cinval`). Every step on the slow path drops the whole cache (it may write memory, change misa, the
  translation, or anything else).
- **HTIF's `done` is tested only after a slow step** (and once at the start): a fast step never changes `k`
  (`Step_Dispatch.stepOf_next_k`).

Every function takes the code knob; the loops are `@[specialize code]` and everything else `@[inline]`, so each
engine's loop is compiled for its code alone (`Instruction_Code/Code_Knob.lean`).

The compiled loops step with `stepCF`, `stepC` with the cache entry read where the code's arm matches on it (the
entry stays borrowed); `stepC_eq_stepCF` (`@[csimp]`) makes them equal, so every theorem about `stepC` holds of the
code. As RV32's, `stepC` hands the arms `next` and `jump` as `finNext` and `finJump`, an end per arm that the
compiler copies into each arm that ends so; the other ends stay lambdas. The cache lives inside one run (`run`
starts it empty), so the engine's state, load, view and commit line are `fast`'s. The proof that `run code` is the
step dispatch's run, by a simulation under `CacheOK`, for every code with the contract: `Cache_Dispatch/Sound.lean`.
-/
import LIFTRV64Sail.Instruction_Code.Code_Knob

namespace LIFTRV64Sail.Cache_Dispatch

open LIFT LIFTRV LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Instruction_Code

/-! ## The cache -/

/-- The decode cache: entry `j` of array `i` is the decoded instruction of the RAM word at the physical address
`0x80000000 + 4096 * i + 4 * j`; an array is `#[]` until its page has an entry, then 1024 entries; `unknownOf code`
is no entry. -/
abbrev DC (code : CodeKnob) := Array (Array (DecodedOf code))

/-- The table entry of the page of the physical address `a`: RAM's pages are 0 .. 2^19 - 1; the others are larger
than any table (they are never filled). -/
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

/-- Page entry `i` replaced by `f` of its array: the array is taken out of the table first (so it is not shared
and `f` changes it in place), as `Fast_Engine.modPage` does with a page of memory. -/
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

/-- Record `d` as the entry of the word of `a` (the table grown, and the page's array made, when needed). -/
@[noinline, specialize code] def cset (code : CodeKnob) (c : DC code) (a : UInt32) (d : DecodedOf code) : DC code :=
  modTable code (grow code c (pageIdx a)) (pageIdx a) fun p => fillSlot code p (slotIdx a) d

/-- Drop the entry of the word of `a`. -/
@[noinline, specialize code] def cclear (code : CodeKnob) (c : DC code) (a : UInt32) : DC code :=
  modTable code c (pageIdx a) fun p => clearSlot code p (slotIdx a)

/-- The first of the two 4-byte slots of the 8-byte-aligned word of the physical address `ea` (the cache's key:
`ea`'s low 32 bits). -/
@[inline] def slot0 (ea : UInt64) : UInt32 := (ea.toUInt32 >>> 3) <<< 3

/-- After a store at the physical address `ea` (whose bytes lie in the 8-byte-aligned word of `ea`): drop the
entries of that word's two 4-byte slots, when they have one. A store to a word that was never run, the common
case, changes nothing. -/
@[inline] def cinval (code : CodeKnob) (c : DC code) (ea : UInt64) : DC code :=
  let a0 := slot0 ea
  let a1 := a0 + 4
  if isUnknownOf code (cget code c a0) && isUnknownOf code (cget code c a1) then c
  else cclear code (cclear code c a0) a1

/-! ## A step -/

/-- The result of a step: a fast step (`next`, with the cache; `k` is unchanged, so the loop keeps its own), or
the slow path's result (`slow`; the loop drops the cache). -/
inductive RC (code : CodeKnob) where
  | next (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (minstret mcycle mtime mip : UInt64)
      (minc cnt : Bool)
  | slow (r : R)

/-- `Fast_Engine.fin` (Sail's `minstret` update, then every second step the clock tick), with the cache. -/
@[inline] def finC (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (cnt : Bool) (k : K) : RC code :=
  let h := k.hot
  let minstret := if h.mincB then minstret + 1 else minstret
  if cnt then
    let mcycle := if h.mcycB then mcycle + 1 else mcycle
    let mtime := mtime + 1
    let mip := if h.mtimecmp ≤ mtime then mip ||| 0x80 else mip &&& 0xFFFFFFFFFFFFFF7F
    .next pc x pages c minstret mcycle mtime mip h.mincB false
  else .next pc x pages c minstret mcycle mtime mip h.mincB true

/-- `finC` after an instruction that retires at `pc + 4` and changes nothing else (a branch not taken, FENCE): the
arms' `next` in `stepC`, a function of `()` that the compiler expands in each arm that calls it. -/
@[inline] def finNext (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (cnt : Bool) (k : K) (_ : Unit) : RC code :=
  finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k

/-- `finC` after a taken branch to `t`: the arms' `jump` in `stepC`, expanded in each arm that calls it. -/
@[inline] def finJump (code : CodeKnob) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (cnt : Bool) (k : K) (t : UInt64) : RC code :=
  finC code t x pages c minstret mcycle mtime mip cnt k

/-- A miss at the virtual `pc`, whose physical address is `a`: fetch and decode as the code's step does (`rd32`,
`decodeOf code`), record the result at `a`, and run it; the slow path when the decoder does not know the word. -/
@[noinline, specialize code] def missC (code : CodeKnob) (pc : UInt64) (a : UInt32) (x : Regs) (pages : Pages)
    (c : DC code) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : RC code :=
  let d := decodeOf code (rd32 pages a) k
  let c := cset code c a d
  execOf code d pc x pages k
    (fun _ => finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k)
    (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
    (fun t => finC code t x pages c minstret mcycle mtime mip cnt k)
    (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
    (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
    (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))
    (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))

/-- One step: `Fast_Engine`'s guards (no interrupt can be taken, the pc 4-aligned, its physical address `ppc` a
plain RAM address); then the instruction cached at `ppc`, or on a miss `missC`; else the slow path. The code's arms
with the cache's ends of a step: `finC` for `fin` (for `next` and `jump` as `finNext` and `finJump`, which the
compiler copies into each arm), a store dropping the entries of the word it writes (`cinval`), the slow path's
result wrapped in `slow`. -/
@[inline] def stepC (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : RC code :=
  let h := k.hot
  if noIrq mip h && pc &&& 3 == 0 then
    let ppc := xlF h pages pc
    if ramOK h ppc 3 then
      execOf code (cget code c ppc.toUInt32) pc x pages k
        (finNext code pc x pages c minstret mcycle mtime mip cnt k)
        (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (finJump code x pages c minstret mcycle mtime mip cnt k)
        (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
        (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))
        (fun _ => missC code pc ppc.toUInt32 x pages c minstret mcycle mtime mip minc cnt k)
    else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
  else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)

/-! ## The step with the cache entry read in place

`stepC` looks the physical pc up with `cget`, which returns the entry from one of three places (the page's array,
or `unknownOf code` twice): in the C code the entry reaches the instruction's `match` through a join point, which
takes it as an owned reference, so its reference count goes up and back down at every step. `stepCF` reads the
entry where the code's arm matches on it, as a run of blocks does, so it stays borrowed; with no entry it calls
`missC` straight away (the code's arm on `unknownOf code` is its miss, `execOf_unknown`). `stepCF` is `stepC`
(`stepC_eq_stepCF`, `@[csimp]`): every cache and block engine's compiled loop steps with it, and every theorem about
`stepC` holds of that code unchanged. -/

/-- A code's arm on its unknown instruction is the miss. -/
theorem execOf_unknown {β : Type} (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : Reg → UInt64 → β) (jump : UInt64 → β)
    (jumpWrite : UInt64 → Reg → UInt64 → β) (store : Pages → UInt64 → β) (slow miss : Unit → β) :
    execOf code (unknownOf code) pc x pages k next nextWrite jump jumpWrite store slow miss = miss () := by
  cases code <;> rfl

/-- `stepC`, with the cache entry read where the code's arm matches on it, and with the guards and the code's arm
reading `K` from `kd` (the end of a step, the miss and the slow path from `k`). `stepCF` is it at `kd = k`; the loop
folded to Bare translation and the profile's `misa` (`Profile_Fold.lean`) calls it with `kd` a copy of `k` whose
translation flags and misa bits are literals. -/
@[inline] def stepCFK (kd : K) (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : RC code :=
  let h := kd.hot
  if noIrq mip h && pc &&& 3 == 0 then
    let ppc := xlF h pages pc
    if ramOK h ppc 3 then
      let a := ppc.toUInt32
      let i := pageIdx a
      if hi : i < c.usize then
        let p := c.uget i (ar_lt hi)
        let j := slotIdx a
        if h2 : j < p.usize then
          execOf code (p.uget j (ar_lt h2)) pc x pages kd
            (finNext code pc x pages c minstret mcycle mtime mip cnt k)
            (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
            (finJump code x pages c minstret mcycle mtime mip cnt k)
            (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
            (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
            (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))
            (fun _ => missC code pc a x pages c minstret mcycle mtime mip minc cnt k)
        else missC code pc a x pages c minstret mcycle mtime mip minc cnt k
      else missC code pc a x pages c minstret mcycle mtime mip minc cnt k
    else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)
  else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)

/-- `stepC`, with the cache entry read where the code's arm matches on it. -/
@[inline] def stepCF (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : RC code :=
  stepCFK k code pc x pages c minstret mcycle mtime mip minc cnt k

/-- **`stepC` is `stepCF`**: the compiled code steps with the cache entry read in place. -/
@[csimp] theorem stepC_eq_stepCF : @stepC = @stepCF := by
  funext code pc x pages c minstret mcycle mtime mip minc cnt k
  simp only [stepC, stepCF, stepCFK, cget]
  by_cases hg : (noIrq mip k.hot && pc &&& 3 == 0) = true
  · simp only [hg, ↓reduceIte]
    by_cases hr : ramOK k.hot (xlF k.hot pages pc) 3 = true
    · simp only [hr, ↓reduceIte]
      by_cases h : pageIdx (xlF k.hot pages pc).toUInt32 < c.usize
      · simp only [h, ↓reduceDIte]
        by_cases h2 : slotIdx (xlF k.hot pages pc).toUInt32 < (c.uget (pageIdx (xlF k.hot pages pc).toUInt32) (ar_lt h)).usize
        · simp only [h2, ↓reduceDIte]
        · simp only [h2, ↓reduceDIte, execOf_unknown]
      · simp only [h, ↓reduceDIte, execOf_unknown]
    · simp only [hr, Bool.false_eq_true, ↓reduceIte]
  · simp only [hg, Bool.false_eq_true, ↓reduceIte]

/-! ## The run loop -/

/-- At most `n` steps, with the cache `c`; `done` is not tested here before a step (the caller has tested it, and
a fast step keeps `k`). After a slow step: stop when HTIF is done (and a step is left), else go on with the cache
dropped. Returns `Fast_Engine.loop`'s result. -/
@[specialize code] def loopC (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    match stepC code pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt => loopC code pc x pages c minstret mcycle mtime mip minc cnt k n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.hot.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n)
      else loopC code pc x pages #[] minstret mcycle mtime mip minc cnt k n

/-- At most `n` steps from `m`, with an empty cache: `done` tested once here, then `loopC`. -/
@[inline] def run (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.hot.done && n != 0 then (m, .done, n)
  else loopC code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path (`lift_run64 stats`). -/
@[specialize code] def loopCStats (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (slow : Nat) :
    Nat → M × Fast_Engine.Stop × Nat × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    match stepC code pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt =>
      loopCStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.hot.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n, slow + 1)
      else loopCStats code pc x pages #[] minstret mcycle mtime mip minc cnt k (slow + 1) n

/-- `run`, counting the steps of the slow path. -/
@[inline] def runStats (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  if m.k.hot.done && n != 0 then (m, .done, n, 0)
  else loopCStats code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRV64Sail.Cache_Dispatch
