/-
Differential test of the legacy model's fast core-`BitVec` forms against the operations'
definitions.

  (cd formal/lean && LEAN_PATH=$PWD/.olean-dev lean --run ../../pass/lean/tools/tests/legacy_fast_check.lean)

The `@[csimp]` theorems in `Translation/LegacyFast` already PROVE every fast form equal to its
operation for every input; this checks that the code which runs agrees too. The operations below
(`BitVec.ofNat`, `+`, `<<<`, `bv_sext`, `sem_get_mask`, `mem_to_bus`, ...) run the fast forms,
since this file is compiled after the swaps. Each reference `spec*` is the definition written
again on `Nat` and `Int` (`%`, `^`, `/`, `testBit`), which no `@[csimp]` theorem replaces, and
every input is built with `BitVec.ofNatLT`, so no fast form makes the inputs.

Inputs: widths 0 to 200 (around 62, 63, 64, 128 and 129, where the fast forms change path);
values that are zero, one, all ones, the sign bit alone, the bits below it, and patterns;
unreduced naturals and negative integers for `ofNat` and `ofInt`; shift amounts 0, 1, around
the width and far past it; result widths narrower and wider; get_mask masks that are zero, single
bits, runs of ones (low, across bit 63, up to the mask's width) and two runs (the definition's
path); a mask given as a literal (`maskRun` computed once, as in a model); whole-array memories
with entries narrower, as wide as and wider than their slot, and a slot past the address space;
byte-enable writes with 8-bit bytes, with one-bit bytes (the bit-level write masks lhd emits) on
words up to 470 bits, and with a last byte that runs past the word. The model's memories as data
(`LMem`, Translation/LegacyMem: a word table over a base function): the same loads and byte-enable
writes made on an `LMem`, the enable-gated forms with the enable off and on, and 4000 writes,
loads and byte-enable writes in a row on a 256-word memory against an array of its words.

Prints `PASS legacy_fast: <n> cases` or one `FAIL` line per disagreement (at most 20).
-/
import LeanSemanticPrimitives.Translation.LegacyFast
import LeanSemanticPrimitives.Translation.LegacyMem

/-! ## The definitions, on `Nat` and `Int` -/

def specToInt (w u : Nat) : Int := if 2 * u < 2 ^ w then (u : Int) else (u : Int) - (2 ^ w : Nat)
def specOfInt (w : Nat) (i : Int) : Nat := (i % ((2 ^ w : Nat) : Int)).toNat
/-- `sem_get_mask`: bit `j` of the result is bit `i_j` of `x`, `i_0 < i_1 < ...` the mask's bits. -/
def specGetMask (b x mw M : Nat) : Nat := Id.run do
  let mut r := 0
  let mut j := 0
  for i in [0:mw] do
    if M.testBit i then
      if x.testBit i then r := r + 2 ^ j
      j := j + 1
  return r % 2 ^ b
/-- `x <<< s` and `x.sshiftRight s`; a shift past the width is not computed as a power. -/
def specShl (w u s : Nat) : Nat := if s ≥ w then 0 else (u * 2 ^ s) % 2 ^ w
def specSra (w u s : Nat) : Nat :=
  let i := specToInt w u
  if s ≥ w then specOfInt w (if i < 0 then -1 else 0) else specOfInt w (i / ((2 ^ s : Nat) : Int))
def specPack (e a k : Nat) (f : Nat → Nat) : Nat := Id.run do
  let mut r := 0
  for i in [0:k] do
    if i < 2 ^ a then r := r + (f i % 2 ^ e) * 2 ^ (i * e)
  return r

/-! ## Inputs -/

def bv (w n : Nat) : BitVec w := BitVec.ofNatLT (n % 2 ^ w) (Nat.mod_lt _ (Nat.two_pow_pos w))

def widths : List Nat := [0, 1, 2, 7, 8, 31, 32, 33, 61, 62, 63, 64, 65, 100, 127, 128, 129, 200]

def vals (w : Nat) : List Nat :=
  let M := 2 ^ w - 1
  ([0, 1, 2, M, M - 1, 2 ^ (w - 1), 2 ^ (w - 1) - 1, M / 3, M / 7 * 5, 0x9E3779B97F4A7C15 % (M + 1)].map
    (· % 2 ^ w)).eraseDups

def amounts (w : Nat) : List Nat := [0, 1, 2, w - 1, w, w + 1, 62, 63, 64, 200, 4294967295].eraseDups

def run (s L : Nat) : Nat := (2 ^ L - 1) * 2 ^ s

def masks (mw : Nat) : List Nat :=
  let cuts := [0, 1, 31, 62, 63, 64, 65, 127, 128, mw / 2, mw - 1].filter (· < mw)
  let lens := [1, 2, 8, 62, 63, 64, 65, mw]
  ([0, 2 ^ mw - 1, run 0 1 ||| run 5 2, (2 ^ mw - 1) / 3]
    ++ (cuts.flatMap fun s => lens.filterMap fun L => if s + L ≤ mw then some (run s L) else none)
    ++ (cuts.flatMap fun s => if s + 8 ≤ mw then [run s 3 ||| run (s + 5) 2] else [])).map (· % 2 ^ mw)

/-- `sem_get_mask` on literal masks, as the model writes it: `maskRun` is a closed term. -/
def litMasks (x : BitVec 120) : List Nat :=
  [(sem_get_mask x (BitVec.ofInt 120 (Int.ofNat 590295810358705651712)) : BitVec 1).toNat,
   (sem_get_mask x (BitVec.ofInt 120 (Int.ofNat 4294967295)) : BitVec 32).toNat,
   (sem_get_mask x (BitVec.ofInt 120 (Int.ofNat 1329227995784915872903807060280344575)) : BitVec 64).toNat,
   (sem_get_mask x (BitVec.ofInt 120 (Int.ofNat 0x1F000000000000000)) : BitVec 3).toNat]

def litSpec (x : Nat) : List Nat :=
  [specGetMask 1 x 120 590295810358705651712, specGetMask 32 x 120 4294967295,
   specGetMask 64 x 120 1329227995784915872903807060280344575, specGetMask 3 x 120 0x1F000000000000000]

def main : IO UInt32 := do
  let mut n := 0
  let mut fails : Array String := #[]
  let check := fun (fails : Array String) (ok : Bool) (what : String) =>
    if ok then fails else fails.push what
  for w in widths do
    for u in vals w do
      let x := bv w u
      -- ofNat, ofInt (unreduced naturals, negative integers)
      for k in [u, u + 2 ^ w, u * 2 ^ (w + 3) + 5, 2 ^ (w + 70) + u] do
        n := n + 1
        fails := check fails ((BitVec.ofNat w k).toNat == k % 2 ^ w) s!"ofNat {w} {k}"
      for i in [(u : Int), -(u : Int), -(u : Int) - 1, -((2 ^ (w + 65) : Nat) : Int) + u] do
        n := n + 1
        fails := check fails ((BitVec.ofInt w i).toNat == specOfInt w i) s!"ofInt {w} {i}"
      n := n + 2
      fails := check fails (x.toInt == specToInt w u) s!"toInt {w} {u}"
      fails := check fails (bitvec_nonzero x == (u != 0)) s!"nonzero {w} {u}"
      -- zext, sext to every width
      for b in widths do
        n := n + 2
        fails := check fails ((bv_zext x : BitVec b).toNat == u % 2 ^ b) s!"zext {w}->{b} {u}"
        fails := check fails ((bv_sext x : BitVec b).toNat == specOfInt b (specToInt w u)) s!"sext {w}->{b} {u}"
      -- shifts
      for s in amounts w do
        n := n + 3
        fails := check fails ((x <<< s).toNat == specShl w u s) s!"shl {w} {u} {s}"
        fails := check fails ((x.sshiftRight s).toNat == specSra w u s) s!"sshiftRight {w} {u} {s}"
        fails := check fails ((sem_sra x (bv 32 s)).toNat == specSra w u (s % 2 ^ 32)) s!"sem_sra {w} {u} {s}"
      -- arithmetic against every value of the width
      for v in vals w do
        let y := bv w v
        n := n + 5
        fails := check fails ((x + y).toNat == (u + v) % 2 ^ w) s!"add {w} {u} {v}"
        fails := check fails ((x - y).toNat == (2 ^ w - v + u) % 2 ^ w) s!"sub {w} {u} {v}"
        fails := check fails ((x * y).toNat == (u * v) % 2 ^ w) s!"mul {w} {u} {v}"
        fails := check fails ((sem_udiv x y).toNat == (if v = 0 then 0 else u / v)) s!"udiv {w} {u} {v}"
        fails := check fails ((x == y) == (u == v)) s!"eq {w} {u} {v}"
      n := n + 2
      fails := check fails ((-x).toNat == (2 ^ w - u) % 2 ^ w) s!"neg {w} {u}"
      fails := check fails ((~~~x).toNat == 2 ^ w - 1 - u) s!"not {w} {u}"
  -- get_mask: values of several widths, masks of several widths, results narrower and wider
  for wx in [1, 7, 33, 63, 64, 65, 129, 200] do
    for mw in [wx, wx + 3, max 1 (wx / 2)] do
      for M in masks mw do
        for u in vals wx do
          for b in [1, 8, 63, 64, 70, 200] do
            n := n + 1
            let r : BitVec b := sem_get_mask (bv wx u) (bv mw M)
            fails := check fails (r.toNat == specGetMask b u mw M) s!"get_mask x={wx}:{u} mask={mw}:{M} b={b}"
  for u in vals 120 do
    n := n + 4
    fails := check fails (litMasks (bv 120 u) == litSpec u) s!"get_mask literal masks {u}"
  -- whole-array memories: entries of 8 bits at 2 address bits; slots of 8, 10 and 6 bits; a slot
  -- past the address space (n = 5 > 2 ^ 2)
  let img : Nat → Nat := fun i => i * 37 + 200
  let m : BitVec 2 → BitVec 8 := fun a => bv 8 (img a.toNat)
  for (k, w) in [(4, 32), (3, 30), (4, 24), (5, 40), (1, 8), (4, 64)] do
    n := n + 1
    fails := check fails ((mem_to_bus m k w).toNat == specPack (w / k) 2 k (fun i => img i % 2 ^ 8) % 2 ^ w)
      s!"mem_to_bus {k} {w}"
  for busv in [0, 0xDEADBEEF, 2 ^ 32 - 1] do
    for k in [0, 2, 4, 5] do
      let m2 := mem_load m (bv 32 busv) k
      for a in [0, 1, 2, 3] do
        n := n + 1
        let want := if a < k then (busv >>> (a * 8)) % 2 ^ 8 else img a % 2 ^ 8
        fails := check fails ((m2 (bv 2 a)).toNat == want) s!"mem_load {busv} {k} {a}"
  -- byte-enable writes: 32-bit words of 8-bit bytes, every byte enable
  let mw : BitVec 2 → BitVec 32 := fun a => bv 32 (0x11223344 * (a.toNat + 1))
  for be in [0:16] do
    for a in [0, 3] do
      let m3 := mem_write_be mw (bv 2 a) (bv 32 0xAABBCCDD) (bv 4 be) 8
      for r in [0, 1, 2, 3] do
        n := n + 1
        let old := (0x11223344 * (r + 1)) % 2 ^ 32
        let want := if r ≠ a then old else Id.run do
          let mut v := old
          for i in [0:4] do
            if be.testBit i then
              v := v - ((v >>> (8 * i)) % 256) * 2 ^ (8 * i) + ((0xAABBCCDD >>> (8 * i)) % 256) * 2 ^ (8 * i)
          return v
        fails := check fails ((m3 (bv 2 r)).toNat == want) s!"mem_write_be be={be} a={a} r={r}"
  -- byte-enable writes of any shape: one-bit bytes (lhd's bit-level write masks) on 70- and
  -- 470-bit words, and 8-bit bytes whose last one runs past a 130-bit word
  let specBe (d bw be bevN old new : Nat) : Nat := Id.run do
    let mut v := old
    for i in [0:be] do
      if bevN.testBit i then
        for j in [i * bw:(i + 1) * bw] do
          if j < d then
            v := if new.testBit j then v ||| 2 ^ j else v &&& (2 ^ d - 1 - 2 ^ j)
    return v
  for (d, bw, be) in [(70, 1, 70), (470, 1, 470), (130, 8, 17), (64, 8, 8), (3, 1, 3), (8, 4, 1)] do
    let img : BitVec 2 → BitVec d := fun a => bv d ((2 ^ d - 1) / (a.toNat + 2))
    let nv := (2 ^ d - 1) / 5 * 3
    for bevN in [0, 1, 2 ^ be - 1, (2 ^ be - 1) / 3, 2 ^ (be - 1), 0x5A5A5A5A5A5A5A5A % 2 ^ be] do
      let m4 := mem_write_be img (bv 2 1) (bv d nv) (bv be bevN) bw
      for r in [0, 1] do
        n := n + 1
        let old := ((2 ^ d - 1) / (r + 2)) % 2 ^ d
        let want := if r = 1 then specBe d bw be bevN old (nv % 2 ^ d) else old
        fails := check fails ((m4 (bv 2 r)).toNat == want) s!"mem_write_be d={d} bw={bw} bev={bevN} r={r}"
        n := n + 1
        fails := check fails ((masked_word_update (bv d old) (bv d nv) (bv be bevN) bw).toNat ==
          specBe d bw be bevN old (nv % 2 ^ d)) s!"masked_word_update d={d} bw={bw} bev={bevN} old={old}"
  -- the memories as data (`LMem`): what each operation reads, against the cases above
  let lm := LMem.ofFn m
  for busv in [0, 0xDEADBEEF, 2 ^ 32 - 1] do
    for k in [0, 2, 4, 5] do
      for c in [false, true] do
        let m2 := LMem.loadIf c lm (bv 32 busv) k
        for a in [0, 1, 2, 3] do
          n := n + 1
          let want := if c && a < k then (busv >>> (a * 8)) % 2 ^ 8 else img a % 2 ^ 8
          fails := check fails ((m2.read (bv 2 a)).toNat == want) s!"LMem.loadIf {c} {busv} {k} {a}"
  for (k, w) in [(4, 32), (3, 30), (5, 40)] do
    n := n + 1
    fails := check fails ((mem_to_bus (LMem.read lm) k w).toNat == (mem_to_bus m k w).toNat) s!"LMem mem_to_bus {k} {w}"
  for (d, bw, be) in [(70, 1, 70), (470, 1, 470), (130, 8, 17), (8, 4, 1)] do
    let img : BitVec 2 → BitVec d := fun a => bv d ((2 ^ d - 1) / (a.toNat + 2))
    let nv := (2 ^ d - 1) / 5 * 3
    for bevN in [0, 1, 2 ^ be - 1, 0x5A5A5A5A5A5A5A5A % 2 ^ be] do
      for c in [false, true] do
        let m4 := LMem.writeBEIf c (LMem.ofFn img) (bv 2 1) (bv d nv) (bv be bevN) bw
        for r in [0, 1] do
          n := n + 1
          let old := ((2 ^ d - 1) / (r + 2)) % 2 ^ d
          let want := if c && r = 1 then specBe d bw be bevN old (nv % 2 ^ d) else old
          fails := check fails ((m4.read (bv 2 r)).toNat == want) s!"LMem.writeBEIf {c} d={d} bw={bw} bev={bevN} r={r}"
  -- 4000 operations in a row on a 256-word memory of 16-bit words, against an array of its words:
  -- writes (gated on and off), byte-enable writes of two 8-bit bytes, loads of the low 8 entries
  -- from a 128-bit bus; every word read back every 500 operations
  let mut mem : LMem 8 16 := LMem.ofFn fun a => bv 16 (a.toNat * 257)
  let mut ref : Array Nat := (Array.range 256).map (· * 257 % 2 ^ 16)
  let mut x := 12345
  for t in [0:4000] do
    x := (x * 1103515245 + 12345) % 2 ^ 31
    let a := x % 256
    let v := (x >>> 8) % 2 ^ 16
    match t % 4 with
    | 0 | 1 =>
      let c := x % 7 != 0
      mem := LMem.writeIf c mem (bv 8 a) (bv 16 v)
      if c then ref := ref.set! a v
    | 2 =>
      let bev := (x >>> 24) % 4
      mem := LMem.writeBEIf (bev != 0) mem (bv 8 a) (bv 16 v) (bv 2 bev) 8
      let old := ref[a]!
      let lo := if bev.testBit 0 then v % 256 else old % 256
      let hi := if bev.testBit 1 then v / 256 else old / 256
      ref := ref.set! a (hi * 256 + lo)
    | _ =>
      let bus := x * 0x9E3779B97F4A7C15 * (x + 1)
      mem := LMem.loadIf (x % 5 == 0) mem (bv 128 bus) 8
      if x % 5 == 0 then
        for k in [0:8] do ref := ref.set! k (((bus % 2 ^ 128) >>> (k * 16)) % 2 ^ 16)
    if t % 500 == 499 then
      for r in [0:256] do
        n := n + 1
        fails := check fails ((mem.read (bv 8 r)).toNat == ref[r]!) s!"LMem sequence t={t} r={r}"
  for f in fails.toList.take 20 do IO.println s!"FAIL {f}"
  if fails.isEmpty then
    IO.println s!"PASS legacy_fast: {n} cases"
    return 0
  IO.println s!"FAIL legacy_fast: {fails.size} of {n} cases"
  return 1
