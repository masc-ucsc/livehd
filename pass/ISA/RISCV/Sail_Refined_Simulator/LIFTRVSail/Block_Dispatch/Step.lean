/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the block dispatch (basic blocks over the decode cache, milestone M5c), for any code

The dispatch of the engines `fast+block` (M5c's `block`) and `generated+block`: `Fast_Engine`'s state with the
cache dispatch's decode cache and step (`Cache_Dispatch`), and basic blocks: runs of cached instructions
taken with no per-step guard, no per-step counter update and no per-step fuel test. Each instruction is
the code's arm (`Instruction_Code.execOf code`) with the block's ends of a step (`execI`).

- **A block** is a run of entries of the decode cache from a pc: the entries `p[j], p[j+1], …` of
  the array `p` of the pc's page, from the pc's slot `j`. It ends at a taken branch or jump, at a
  word with no entry (or one the decoder does not know), at an instruction whose own guard fails (a
  load or store that is not a plain RAM access, a jump target that is not `jumpOK`), at a store to a
  word that has an entry, and at the end of the page. An instruction that falls through (the code's
  `next`, `nextWrite`) does not end it. A jump (`jump`, `jumpWrite`) to a 4-aligned target goes straight
  into the target's block (block chaining): the checks below cover the whole run of blocks.
- **The fetch guard is the cache's.** An entry is made only by the cache's miss, after `stepC`'s guard
  `ramOK k pc 3` held; `k` changes only on a slow step, and a slow step drops the whole cache. So a
  pc with an entry is in RAM, aligned and outside HTIF: a block tests only that the entry exists
  and, at its entry and at a jump target, that the pc is 4-aligned.
- **One interrupt test per run of blocks**, by a budget of steps (`irqBudget`): when interrupts are
  off in Machine mode, or no enabled interrupt is pending and the timer's is masked (MTIE off), no
  interrupt can become takeable on the fast path (a fast step changes only `mip.MTI`, `Fast_Engine.fin`);
  with MTIE on, the run stops before `mtime` can reach `mtimecmp` (`Arch_Model`'s `tick_clock` every
  second step, `clint_dispatch`: `mip.MTI := mtimecmp ≤ mtime`).
- **Fuel** is a `UInt64` budget counted down per instruction, at most the run's fuel less one. The compiled
  loop takes it per straight-line part instead (G4's per-block fuel, `execBlockF`): at a block's entry or a
  jump target, the slots up to the page array's end or the budget's (`limOf`), so an instruction tests only
  `j < lim`; `enterBlock_eq_enterBlockF` (`@[csimp]`, from `execBlockF_eq`) makes the two equal.
- **The counters** (`minstret`, `mcycle`, `mtime`, `mip.MTI`, `minc`, the clock's parity) are updated
  once at the end of a run of blocks, by the closed form `adv` of that many `Fast_Engine.fin` updates.
- **Invalidation as in the cache dispatch.** A store drops the entry of the word it writes when that
  word has one (and then the run of blocks ends, since the page array it holds is out of date); a store
  to a word with no entry changes no entry. A slow step drops the whole cache.

After each run of blocks, the loop `loopB` takes one step of the cache dispatch (`Cache_Dispatch.stepC
code`) exactly as `Cache_Dispatch.loopC` does. The loops are `@[specialize code]`, so each engine's loop is
compiled for its code alone. As `Cache_Dispatch.stepC` does (see its module's header), `execI` hands the
arms the ends of a step as partial applications (`nextEnd …`, `jumpWriteEnd …`, `storeEndAt …`), which the
compiler copies into each arm, as M5c's arms had them; one shared end (G4) made the C
compiler's register allocation worse along every arm's path of a run of blocks (`fast+block` 5% slower on
`sort`). The proof that `run code` is `Cache_Dispatch.run code`, for every code with the contract:
`Block_Dispatch/Sound.lean`.
-/
import LIFTRVSail.Cache_Dispatch.Step

namespace LIFTRVSail.Block_Dispatch

open LIFT LIFTRV LIFTRVSail.Fast_Engine LIFTRVSail.Instruction_Code LIFTRVSail.Cache_Dispatch

/-! ## The counters of a run of blocks -/

/-- The counters a step of the fast path updates (`Fast_Engine.fin`). -/
structure Ctr where
  minstret : UInt64
  mcycle   : UInt64
  mtime    : UInt64
  mip      : UInt32
  minc     : Bool
  cnt      : Bool

/-- `mip` after a clock tick to `mtime`: `mip.MTI := mtimecmp ≤ mtime` (`Fast_Engine.fin`, `Arch_Model`'s
`clint_dispatch`). -/
@[inline] def mipT (k : K) (mip : UInt32) (mtime : UInt64) : UInt32 :=
  if k.mtimecmp ≤ mtime then mip ||| 0x80 else mip &&& 0xFFFFFF7F

/-- The counters after `i` steps of the fast path from `C`: `i` updates of `Fast_Engine.fin` at once.
`minstret` goes up by `i` (when `mcountinhibit.IR` is off); a tick ends each step that starts with
`cnt` true, so there are `(i + [cnt]) / 2` ticks, each `mcycle + 1` (unless `mcountinhibit.CY`) and
`mtime + 1`, the last one setting `mip.MTI`; `cnt` flips when `i` is odd. -/
@[inline] def adv (k : K) (i : Nat) (C : Ctr) : Ctr :=
  if i = 0 then C else
  let minc := k.mcountinhibit &&& 4 == 0
  let t := (i + (if C.cnt then 1 else 0)) / 2
  let mtime := C.mtime + UInt64.ofNat t
  { minstret := if minc then C.minstret + UInt64.ofNat i else C.minstret
    mcycle := if k.mcountinhibit &&& 1 == 0 then C.mcycle + UInt64.ofNat t else C.mcycle
    mtime := mtime
    mip := if t = 0 then C.mip else mipT k C.mip mtime
    minc := minc
    cnt := if i % 2 = 0 then C.cnt else !C.cnt }

/-! ## The budget of a run of blocks -/

/-- The most steps a run of blocks takes: 2^30. -/
@[inline] def cap : UInt64 := 0x40000000

/-- How many steps can run from `mip`, `mtime` with `Fast_Engine`'s `noIrq` true at each, untested:
- interrupts off in Machine mode (`noIrq`'s second case): `cap`;
- an enabled interrupt pending: 0 (the next step is the cache dispatch's, which takes it);
- the timer's interrupt masked (`mie.MTIE` off): `cap` (a fast step changes only `mip.MTI`);
- else, with `d = mtimecmp - mtime - 1` ticks before `mtime` reaches `mtimecmp`: `2 * d` steps
  (step `s` starts after `(s + [cnt]) / 2 ≤ d` ticks), at most `cap`; 0 when `mtime ≥ mtimecmp`. -/
@[inline] def irqBudget (mip : UInt32) (mtime : UInt64) (k : K) : UInt64 :=
  if (match k.priv with | .machine => k.mstatus &&& 8 == 0 | _ => false) then cap
  else if mip &&& k.mie != 0 then 0
  else if k.mie &&& 0x80 == 0 then cap
  else if mtime < k.mtimecmp then
    let d := k.mtimecmp - mtime - 1
    if d < 0x20000000 then d + d else cap
  else 0

/-- The budget of a run of blocks with `n + 1` steps of fuel: at most `n` (one is left for the step
of the cache dispatch that follows) and at most `irqBudget`. -/
@[inline] def budget (n : Nat) (mip : UInt32) (mtime : UInt64) (k : K) : UInt64 :=
  let f : UInt64 := if n < 0x40000000 then UInt64.ofNat n else cap
  let q := irqBudget mip mtime k
  if f ≤ q then f else q

/-! ## One instruction in a block -/

/-- What an instruction does in a block: retired, the next one at `pc + 4` (`cont`); retired, a
taken branch or a jump to `t` (`jump`); retired, a store to a word that had an entry, which is
dropped, so the run of blocks ends (`exit`); or not run here (`slow`: no entry, or its own guard
fails), so the run of blocks ends before it. -/
inductive BI (code : CodeKnob) where
  | cont (x : Array UInt32) (pages : Pages)
  | jump (t : UInt32) (x : Array UInt32)
  | exit (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code)
  | slow

/-- The end of a store in a block (`cinval`, unfolded): no entry at its word, go on; else drop it
and end the run of blocks. -/
@[inline] def storeEnd (code : CodeKnob) (c : DC code) (nx : UInt32) (x : Array UInt32) (pages : Pages)
    (ea : UInt32) : BI code :=
  if isUnknownOf code (cget code c ea) then .cont x pages else .exit nx x pages (cclear code c ea)

/-- The end in a block of an instruction that retires at `pc + 4` and changes nothing else (`cont`): the
arms' `next` in `execI`, expanded in each arm that calls it (see the module's header). -/
@[inline] def nextEnd (code : CodeKnob) (x : Array UInt32) (pages : Pages) (_ : Unit) : BI code :=
  .cont x pages

/-- JAL's and JALR's end in a block (`jump t` with `rd := v`): the arms' `jumpWrite` in `execI`. -/
@[inline] def jumpWriteEnd (code : CodeKnob) (x : Array UInt32) (t rd v : UInt32) : BI code :=
  .jump t (rset x rd v)

/-- The end in a block of the store at `pc` (`storeEnd` at `pc + 4`): the arms' `store` in `execI`. -/
@[inline] def storeEndAt (code : CodeKnob) (c : DC code) (pc : UInt32) (x : Array UInt32) (pages' : Pages)
    (ea : UInt32) : BI code :=
  storeEnd code c (pc + 4) x pages' ea

/-- The code's arm on the decoded instruction `d`, in a block: `next`/`nextWrite` are `cont`,
`jump`/`jumpWrite` are `jump t`, a store's `cinval` is `storeEnd`, the slow path and `miss` are `slow`;
`next`, `jumpWrite` and `store` as `nextEnd`, `jumpWriteEnd` and `storeEndAt` applied in part, so the
compiler copies them into each arm (see the module's header). -/
@[inline] def execI (code : CodeKnob) (d : DecodedOf code) (pc : UInt32) (x : Array UInt32) (pages : Pages)
    (c : DC code) (k : K) : BI code :=
  execOf code d pc x pages k
    (nextEnd code x pages)
    (fun rd v => .cont (rset x rd v) pages)
    (fun t => .jump t x)
    (jumpWriteEnd code x)
    (storeEndAt code c pc x)
    (fun _ => .slow)
    (fun _ => .slow)

/-! ## A run of blocks -/

/-- Where a run of blocks ended: the state's pc, registers, pages and cache, and the budget left. -/
structure SR (code : CodeKnob) where
  pc    : UInt32
  x     : Array UInt32
  pages : Pages
  c     : DC code
  b     : UInt64

/-- The entries of a page's array that belong to the page: at most 1024. -/
@[inline] def pageEnd {α : Type} (p : Array α) : USize := if p.usize ≤ 1024 then p.usize else 1024

theorem pageEnd_le {α : Type} (p : Array α) : pageEnd p ≤ p.usize := by
  unfold pageEnd
  split
  · exact USize.le_refl _
  · exact USize.le_of_lt (USize.not_le.mp ‹_›)

theorem lt_of_lt_pageEnd {α : Type} {p : Array α} {j e : USize} (h : j < e) (he : e ≤ p.usize) : j.toNat < p.size :=
  ar_lt (USize.lt_of_lt_of_le h he)

theorem sub_one_lt {b : UInt64} (h : ¬ b = 0) : (b - 1).toNat < b.toNat := by
  have h0 : b.toNat ≠ 0 := fun e => h (UInt64.toNat_inj.mp (by simpa using e))
  rw [UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by simp; omega))]
  simp; omega

/-- The array of the page of `a` and its end (`some`), or none (`none`: no entry in that page). -/
@[inline] def withPage (code : CodeKnob) (c : DC code) (a : UInt32) (none : Unit → SR code)
    (some : (p : Array (DecodedOf code)) → (e : USize) → e ≤ p.usize → SR code) : SR code :=
  let i := pageIdx a
  if hi : i < c.usize then
    let p := c.uget i (ar_lt hi)
    some p (pageEnd p) (pageEnd_le p)
  else none ()

/-- A run of blocks: from the entry `j` of the page's array `p` (`e` its end), the pc `pc`, with
`b` steps of budget. Each instruction is `execI` on the entry; `cont` goes on at `j + 1`, `pc + 4`;
`jump t` goes on at `t` when `t` is 4-aligned (in the same page, the same array; else `t`'s page's
array, when it has one); `exit` and `slow` end the run, after or before the instruction. -/
@[specialize code] def execBlock (code : CodeKnob) (k : K) (c : DC code) (p : Array (DecodedOf code)) (e : USize) (he : e ≤ p.usize) (j : USize)
    (pc : UInt32) (x : Array UInt32) (pages : Pages) (b : UInt64) : SR code :=
  if b = 0 then ⟨pc, x, pages, c, b⟩
  else if h : j < e then
    match execI code (p.uget j (lt_of_lt_pageEnd h he)) pc x pages c k with
    | .cont x pages => execBlock code k c p e he (j + 1) (pc + 4) x pages (b - 1)
    | .jump t x =>
      if t &&& 3 == 0 then
        if t >>> 12 == pc >>> 12 then execBlock code k c p e he (slotIdx t) t x pages (b - 1)
        else withPage code c t (fun _ => ⟨t, x, pages, c, b - 1⟩)
          fun p e he => execBlock code k c p e he (slotIdx t) t x pages (b - 1)
      else ⟨t, x, pages, c, b - 1⟩
    | .exit pc x pages c => ⟨pc, x, pages, c, b - 1⟩
    | .slow => ⟨pc, x, pages, c, b⟩
  else ⟨pc, x, pages, c, b⟩
termination_by b.toNat
decreasing_by all_goals exact sub_one_lt ‹_›

/-- A run of blocks from `pc`, when `pc` is 4-aligned and its page has an array. -/
@[inline] def enterBlock (code : CodeKnob) (k : K) (c : DC code) (pc : UInt32) (x : Array UInt32) (pages : Pages) (b : UInt64) : SR code :=
  if pc &&& 3 == 0 then
    withPage code c pc (fun _ => ⟨pc, x, pages, c, b⟩) fun p e he => execBlock code k c p e he (slotIdx pc) pc x pages b
  else ⟨pc, x, pages, c, b⟩




/-- The straight-line part of a run of blocks from slot `j` of a page array whose entries end at `e`,
with budget `b`: its end `lim` and the budget `r` left after it. From `j < e`: to the array's end `e`
when the budget reaches it (`r = b - (e - j)`), else `b` slots on (`r = 0`); from `j ≥ e`: none
(`lim = e`, `r = b`). -/
@[inline] def limOf (e j : USize) (b : UInt64) : USize × UInt64 :=
  if j < e then
    if (e - j).toUInt64 ≤ b then (e, b - (e - j).toUInt64) else (j + b.toUSize, 0)
  else (e, b)

theorem usize_lt_size (a : USize) : a.toNat < 2 ^ System.Platform.numBits := a.toNat_lt_two_pow_numBits

/-- `limOf`'s parts: `lim ≤ e`; from `j < e`, `j ≤ lim`, `b = r + (lim - j)` and `lim = e` or `r = 0`;
from `j ≥ e`, `lim = e` and `r = b`. -/
theorem limOf_spec (e j : USize) (b : UInt64) :
    (limOf e j b).1 ≤ e ∧
    (j < e → j.toNat ≤ (limOf e j b).1.toNat ∧
      b.toNat = (limOf e j b).2.toNat + ((limOf e j b).1.toNat - j.toNat) ∧
      ((limOf e j b).1 = e ∨ (limOf e j b).2 = 0)) ∧
    (¬ j < e → (limOf e j b).1 = e ∧ (limOf e j b).2 = b) := by
  unfold limOf
  by_cases h : j < e
  · have hl := USize.lt_iff_toNat_lt.mp h
    have hs := USize.toNat_sub_of_le e j (USize.le_of_lt h)
    have he := usize_lt_size e
    simp only [h, ↓reduceIte, true_implies, not_true_eq_false, false_implies, and_true]
    by_cases h2 : (e - j).toUInt64 ≤ b
    · have h2n := UInt64.le_iff_toNat_le.mp h2
      rw [USize.toNat_toUInt64] at h2n
      simp only [h2, ↓reduceIte, USize.le_refl, true_or, and_true, true_and]
      rw [UInt64.toNat_sub_of_le _ _ h2, USize.toNat_toUInt64]
      omega
    · have h2n : b.toNat < (e - j).toNat := by
        have := UInt64.lt_iff_toNat_lt.mp (UInt64.not_le.mp h2)
        rwa [USize.toNat_toUInt64] at this
      have hb : b.toUSize.toNat = b.toNat := by
        rw [UInt64.toNat_toUSize]; apply Nat.mod_eq_of_lt; omega
      have hjb : (j + b.toUSize).toNat = j.toNat + b.toNat := by
        rw [USize.toNat_add, hb]; apply Nat.mod_eq_of_lt; omega
      simp only [h2, ↓reduceIte, or_true, and_true]
      refine ⟨USize.le_iff_toNat_le.mpr (by omega), by omega, ?_⟩
      simp only [UInt64.toNat_zero]
      omega
  · simp only [h, ↓reduceIte, USize.le_refl, false_implies, not_false_eq_true, and_self, implies_true]

theorem limOf_le (e j : USize) (b : UInt64) : (limOf e j b).1 ≤ e := (limOf_spec e j b).1

/-- `limOf` keeps the budget: `r + (lim - j) = b`. -/
theorem limOf_measure (e j : USize) (b : UInt64) :
    (limOf e j b).2.toNat + ((limOf e j b).1.toNat - j.toNat) = b.toNat := by
  obtain ⟨hle, h1, h2⟩ := limOf_spec e j b
  by_cases h : j < e
  · exact (h1 h).2.1.symm
  · obtain ⟨he, hr⟩ := h2 h
    rw [hr, he]
    have := USize.le_iff_toNat_le.mp (USize.not_lt.mp h)
    omega

theorem dec_cont {lim j : USize} {r : UInt64} (h : j < lim) :
    r.toNat + (lim.toNat - (j + 1).toNat) < r.toNat + (lim.toNat - j.toNat) := by
  have hl := USize.lt_iff_toNat_lt.mp h
  have := usize_lt_size lim
  have : (j + 1).toNat = j.toNat + 1 := by
    rw [USize.toNat_add, USize.toNat_one]; apply Nat.mod_eq_of_lt; omega
  omega

/-- The budget after an instruction of the straight-line part, as a `UInt64`. -/
theorem bud_toNat {lim j : USize} {r : UInt64} (h : j < lim) :
    (r + (lim - j - 1).toUInt64).toNat ≤ r.toNat + (lim.toNat - j.toNat) - 1 := by
  have hl := USize.lt_iff_toNat_lt.mp h
  have h1 : (lim - j).toNat = lim.toNat - j.toNat := USize.toNat_sub_of_le _ _ (USize.le_of_lt h)
  have h2 : (lim - j - 1).toNat = lim.toNat - j.toNat - 1 := by
    rw [USize.toNat_sub_of_le _ _ (USize.le_iff_toNat_le.mpr (by rw [h1, USize.toNat_one]; omega)), h1, USize.toNat_one]
  rw [UInt64.toNat_add, USize.toNat_toUInt64, h2]
  exact Nat.le_trans (Nat.mod_le _ _) (by omega)

theorem dec_jump {lim j : USize} {r : UInt64} (h : j < lim) (e' j' : USize) :
    (limOf e' j' (r + (lim - j - 1).toUInt64)).2.toNat + ((limOf e' j' (r + (lim - j - 1).toUInt64)).1.toNat - j'.toNat) <
      r.toNat + (lim.toNat - j.toNat) := by
  rw [limOf_measure]
  have := bud_toNat (r := r) h
  have hl := USize.lt_iff_toNat_lt.mp h
  omega

/-- **A run of blocks with its budget per straight-line part**: `execBlock`, with the budget taken once
for each run of slots up to `lim` (`limOf`), so an instruction tests only `j < lim`; the budget is put
back together (`r + (lim - j)`) where the run ends or jumps. -/
@[specialize code] def execBlockF (code : CodeKnob) (k : K) (c : DC code) (p : Array (DecodedOf code)) (e : USize)
    (he : e ≤ p.usize) (lim : USize) (hl : lim ≤ e) (j : USize) (pc : UInt32) (x : Array UInt32) (pages : Pages)
    (r : UInt64) : SR code :=
  if h : j < lim then
    match execI code (p.uget j (lt_of_lt_pageEnd (USize.lt_of_lt_of_le h hl) he)) pc x pages c k with
    | .cont x pages => execBlockF code k c p e he lim hl (j + 1) (pc + 4) x pages r
    | .jump t x =>
      let b' := r + (lim - j - 1).toUInt64
      if t &&& 3 == 0 then
        if t >>> 12 == pc >>> 12 then
          execBlockF code k c p e he (limOf e (slotIdx t) b').1 (limOf_le e _ b') (slotIdx t) t x pages
            (limOf e (slotIdx t) b').2
        else withPage code c t (fun _ => ⟨t, x, pages, c, b'⟩)
          fun p e he => execBlockF code k c p e he (limOf e (slotIdx t) b').1 (limOf_le e _ b') (slotIdx t) t x
            pages (limOf e (slotIdx t) b').2
      else ⟨t, x, pages, c, b'⟩
    | .exit pc x pages c => ⟨pc, x, pages, c, r + (lim - j - 1).toUInt64⟩
    | .slow => ⟨pc, x, pages, c, r + (lim - j).toUInt64⟩
  else ⟨pc, x, pages, c, r⟩
termination_by r.toNat + (lim.toNat - j.toNat)
decreasing_by
  · exact dec_cont h
  · exact dec_jump h _ _
  · exact dec_jump h _ _


/-- What `execBlockF` keeps of the budget `b` of `execBlock`: in a straight-line part (`j ≤ lim`), `b` is
the budget after it plus the slots left, and the part ends at `e` or with no budget after it; past the
array's end, `lim = e` and `r = b`. -/
def FInv (e lim j : USize) (r b : UInt64) : Prop :=
  (j.toNat ≤ lim.toNat ∧ b.toNat = r.toNat + (lim.toNat - j.toNat) ∧ (lim = e ∨ r = 0)) ∨ (e ≤ j ∧ lim = e ∧ r = b)

theorem limOf_inv (e j : USize) (b : UInt64) : FInv e (limOf e j b).1 j (limOf e j b).2 b := by
  obtain ⟨_, h1, h2⟩ := limOf_spec e j b
  by_cases h : j < e
  · exact Or.inl (h1 h)
  · exact Or.inr ⟨USize.not_lt.mp h, h2 h⟩

theorem bud_eq {lim j : USize} {r b : UInt64} (h : j < lim) (hb : b.toNat = r.toNat + (lim.toNat - j.toNat)) :
    r + (lim - j - 1).toUInt64 = b - 1 := by
  have hl := USize.lt_iff_toNat_lt.mp h
  have h1 : (lim - j).toNat = lim.toNat - j.toNat := USize.toNat_sub_of_le _ _ (USize.le_of_lt h)
  have h2 : (lim - j - 1).toNat = lim.toNat - j.toNat - 1 := by
    rw [USize.toNat_sub_of_le _ _ (USize.le_iff_toNat_le.mpr (by rw [h1, USize.toNat_one]; omega)), h1, USize.toNat_one]
  have hb1 : (1 : UInt64) ≤ b := UInt64.le_iff_toNat_le.mpr (by simp; omega)
  apply UInt64.toNat_inj.mp
  rw [UInt64.toNat_add, USize.toNat_toUInt64, h2, UInt64.toNat_sub_of_le _ _ hb1, UInt64.toNat_one]
  have := b.toNat_lt
  rw [Nat.mod_eq_of_lt (by omega)]
  omega

theorem bud_eq0 {lim j : USize} {r b : UInt64} (h : j < lim) (hb : b.toNat = r.toNat + (lim.toNat - j.toNat)) :
    r + (lim - j).toUInt64 = b := by
  have h1 : (lim - j).toNat = lim.toNat - j.toNat := USize.toNat_sub_of_le _ _ (USize.le_of_lt h)
  apply UInt64.toNat_inj.mp
  rw [UInt64.toNat_add, USize.toNat_toUInt64, h1, ← hb]
  exact Nat.mod_eq_of_lt b.toNat_lt

/-- **`execBlockF` is `execBlock`**, from every split of the budget `FInv` allows. -/
theorem execBlockF_eq (code : CodeKnob) (k : K) (c : DC code) : ∀ (n : Nat) (p : Array (DecodedOf code)) (e : USize)
    (he : e ≤ p.usize) (lim : USize) (hl : lim ≤ e) (j : USize) (pc : UInt32) (x : Array UInt32) (pages : Pages)
    (r b : UInt64), b.toNat = n → FInv e lim j r b →
      execBlockF code k c p e he lim hl j pc x pages r = execBlock code k c p e he j pc x pages b := by
  intro n
  induction n using Nat.strongRecOn with
  | _ n ih =>
  intro p e he lim hl j pc x pages r b hn hinv
  unfold execBlockF execBlock
  by_cases h : j < lim
  · have hje : j < e := USize.lt_of_lt_of_le h hl
    have hl' := USize.lt_iff_toNat_lt.mp h
    have hb : b.toNat = r.toNat + (lim.toNat - j.toNat) := by
      rcases hinv with ⟨_, hb, _⟩ | ⟨hej, hle, _⟩
      · exact hb
      · subst hle; exact absurd (USize.lt_of_lt_of_le hje hej) (USize.lt_irrefl j)
    have hb0 : ¬ b = 0 := by
      intro e0; rw [e0] at hb; simp at hb; omega
    have hor : lim = e ∨ r = 0 := by
      rcases hinv with ⟨_, _, ho⟩ | ⟨hej, _, _⟩
      · exact ho
      · exact absurd (USize.lt_of_lt_of_le hje hej) (USize.lt_irrefl j)
    have hbn : (b - 1).toNat = n - 1 := by
      rw [UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by simp; omega)), UInt64.toNat_one, hn]
    have hlt : n - 1 < n := by omega
    simp only [h, hb0, hje, ↓reduceDIte, ↓reduceIte]
    split
    · next x' pages' heq =>
      rw [heq]
      apply ih (n - 1) hlt _ _ _ _ _ _ _ _ _ _ _ hbn
      left
      have : (j + 1).toNat = j.toNat + 1 := by
        rw [USize.toNat_add, USize.toNat_one]; apply Nat.mod_eq_of_lt; have := usize_lt_size lim; omega
      refine ⟨by omega, by omega, hor⟩
    · next t x' heq =>
      rw [heq]
      simp only [bud_eq h hb]
      split
      · split
        · exact ih (n - 1) hlt _ _ _ _ _ _ _ _ _ _ _ hbn (limOf_inv _ _ _)
        · unfold withPage
          dsimp only
          split
          · exact ih (n - 1) hlt _ _ _ _ _ _ _ _ _ _ _ hbn (limOf_inv _ _ _)
          · rfl
      · rfl
    · next pc' x' pages' c' heq =>
      rw [heq]
      simp only [bud_eq h hb]
    · next heq =>
      rw [heq]
      simp only [bud_eq0 h hb]
  · simp only [h, ↓reduceDIte]
    have hrb : r = b ∧ (b = 0 ∨ ¬ j < e) := by
      rcases hinv with ⟨hjl, hb, ho⟩ | ⟨hej, hle, hr⟩
      · have hjeq : j.toNat = lim.toNat := by have := USize.not_lt.mp h; have := USize.le_iff_toNat_le.mp this; omega
        have hrb : r = b := UInt64.toNat_inj.mp (by omega)
        refine ⟨hrb, ?_⟩
        rcases ho with ho | ho
        · right; subst ho; exact h
        · left; rw [← hrb, ho]
      · exact ⟨hr, Or.inr (USize.not_lt.mpr hej)⟩
    obtain ⟨hrb, hor⟩ := hrb
    subst hrb
    by_cases hb0 : r = 0
    · simp only [hb0, ↓reduceIte]
    · simp only [hb0, hor.resolve_left hb0, ↓reduceIte, ↓reduceDIte]

/-- `enterBlock` with the budget per straight-line part (`execBlockF`). -/
@[inline] def enterBlockF (code : CodeKnob) (k : K) (c : DC code) (pc : UInt32) (x : Array UInt32) (pages : Pages)
    (b : UInt64) : SR code :=
  if pc &&& 3 == 0 then
    withPage code c pc (fun _ => ⟨pc, x, pages, c, b⟩) fun p e he =>
      execBlockF code k c p e he (limOf e (slotIdx pc) b).1 (limOf_le e _ b) (slotIdx pc) pc x pages
        (limOf e (slotIdx pc) b).2
  else ⟨pc, x, pages, c, b⟩

/-- **`enterBlock` is `enterBlockF`**: the compiled run loop (`loopB`, `loopBStats`) takes its runs of blocks
with the budget per straight-line part. -/
@[csimp] theorem enterBlock_eq_enterBlockF : @enterBlock = @enterBlockF := by
  funext code k c pc x pages b
  unfold enterBlock enterBlockF
  split
  · unfold withPage
    dsimp only
    split
    · exact (execBlockF_eq code k c _ _ _ _ _ _ _ _ _ _ _ _ rfl (limOf_inv _ _ _)).symm
    · rfl
  · rfl


/-! ## The run loop -/

/-- At most `n` steps, with the cache `c`: a run of blocks (its budget at most `n - 1`), its
counters by `adv`, then one step of the cache dispatch (`Cache_Dispatch.stepC code`) taken as `Cache_Dispatch.loopC` takes it: after a
fast step go on; after a slow step stop when HTIF is done (and a step is left), else go on with the
cache dropped. `done` is not tested before a run of blocks (the caller has tested it, and fast steps
keep `k`). Returns `Fast_Engine.loop`'s result. -/
@[specialize code] def loopB (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  match n with
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    let B := budget n mip mtime k
    let r := enterBlock code k c pc x pages B
    let i := (B - r.b).toNat
    let C := adv k i ⟨minstret, mcycle, mtime, mip, minc, cnt⟩
    match stepC code r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt =>
      loopB code pc x pages c minstret mcycle mtime mip minc cnt k (n - i)
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n - i != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n - i)
      else loopB code pc x pages #[] minstret mcycle mtime mip minc cnt k (n - i)
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n - i + 1)
termination_by n
decreasing_by all_goals omega

/-- At most `n` steps from `m`, with an empty cache: `done` tested once here, then `loopB`. -/
@[inline] def run (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n)
  else loopB code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path (`lift_run stats`). -/
@[specialize code] def loopBStats (code : CodeKnob) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC code) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (slow : Nat) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  match n with
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    let B := budget n mip mtime k
    let r := enterBlock code k c pc x pages B
    let i := (B - r.b).toNat
    let C := adv k i ⟨minstret, mcycle, mtime, mip, minc, cnt⟩
    match stepC code r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt =>
      loopBStats code pc x pages c minstret mcycle mtime mip minc cnt k slow (n - i)
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n - i != 0 then
        (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n - i, slow + 1)
      else loopBStats code pc x pages #[] minstret mcycle mtime mip minc cnt k (slow + 1) (n - i)
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n - i + 1, slow)
termination_by n
decreasing_by all_goals omega

/-- `run`, counting the steps of the slow path. -/
@[inline] def runStats (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n, 0)
  else loopBStats code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRVSail.Block_Dispatch
