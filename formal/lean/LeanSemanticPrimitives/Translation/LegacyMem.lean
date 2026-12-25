/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
import LeanSemanticPrimitives.Translation.LegacyFast
import Std.Data.TreeMap.Lemmas

/- The legacy fast model's memories, kept as data.

The model used to keep a memory as a function `BitVec a → BitVec d` (SemanticPrimitives'
`mem_write`: `fun x => if x = a then v else m x`). Lean's compiler eta-expands a definition whose
type ends in a function, and an `if` whose arms are functions: the address the closure is applied
to becomes one more parameter, and everything the definition computes moves under it. Each read
of a memory then ran the definition again, writes, data and the reads of the memory below
included. A memory-valued node of the bridge model (`<Top>_fvN i s`) was compiled as
`fvN i s x`, so the state held `fvN i s` partly applied, and a read of cycle n's memory
re-evaluated cycle n's write cone, which read cycle n-1's memory again: with k reads per cycle a
read of cycle n cost about k^n (measured: 3.3x per cycle, 18 cycles past ten minutes). A model
whose whole state is one memory had the same problem in `<Top>_next`, since the compiler
represents a record of one field as that field.

`LMem a d` is a value, not a function. It is a word table (`Std.TreeMap`, from the address's
`toNat` to the word written there) over a base function (the power-on image, a ROM's table, or a
checkpoint's restored table), taken up to equal reads: `LMem a d` is the quotient of `LMem.Raw`
by "reads the same at every address". The compiler represents a quotient as its underlying value
and a `Raw` as a two-field object, so no definition whose value is a memory is eta-expanded: a
write computes its address and data once, when it is made, and a read is one table lookup
(`O(log n)`), whatever happened in earlier cycles.

The quotient is what keeps the proofs as they were. The certificate model rebuilds a memory from
the certificate's image (`LMem.ofFn (memdec ..)`), whose table is empty, and the fast model's
next state holds the table its writes built. They are equal as `LMem`s because they read the same
(`LMem.ext`, from `Quot.sound`), so `<Top>_next_refines_fast` keeps its statement, an equality of
state records. Every operation is stated against the function semantics it replaces:
`read_write`, `read_writeBE`, `read_load` and `read_ofFn` say that reading the result is
SemanticPrimitives' `mem_write`, `mem_write_be`, WholeArray's `mem_load` and the function itself;
`Translation/LegacyMemBridge` lifts OpBridge's memory lemmas through them.

This module imports `LegacyFast`, so its bodies are compiled after LegacyFast's `@[csimp]` lemmas
and call their fast forms (`BitVec.ofNat` in a load, `masked_word_update` in a byte-enable
write). Mathlib-free: the legacy model's native driver (build-opt.sh) builds every module it
imports. The axiom gate of its theorems is `Translation/LegacyFastAudit`.
-/

namespace LMem

/-- A memory image as data: `wr` maps an address (its `toNat`) to the word last written there
since `base` was taken; every other address reads `base`. -/
structure Raw (a d : Nat) where
  base : BitVec a → BitVec d
  wr : Std.TreeMap Nat (BitVec d)

/-- The word at `x`: the table's, else the base's. -/
@[inline] def Raw.read {a d : Nat} (r : Raw a d) (x : BitVec a) : BitVec d :=
  match r.wr[x.toNat]? with
  | some v => v
  | none => r.base x

/-- One word written. -/
@[inline] def Raw.write {a d : Nat} (r : Raw a d) (k : BitVec a) (v : BitVec d) : Raw a d :=
  { r with wr := r.wr.insert k.toNat v }

/-- Entry `k` of a whole-array bus: bits `[k*d, (k+1)*d)`. -/
@[inline] def busEntry (d : Nat) {bw : Nat} (bus : BitVec bw) (k : Nat) : BitVec d :=
  BitVec.ofNat d (bus.toNat >>> (k * d))

/-- The table with entries `0 .. n-1` loaded from `bus`. -/
def loadTable {d bw : Nat} (t : Std.TreeMap Nat (BitVec d)) (bus : BitVec bw) (n : Nat) :
    Std.TreeMap Nat (BitVec d) :=
  (List.range n).foldl (fun t k => t.insert k (busEntry d bus k)) t

/-- A whole-array load of entries `0 .. n-1`. -/
@[inline] def Raw.load {a d bw : Nat} (r : Raw a d) (bus : BitVec bw) (n : Nat) : Raw a d :=
  { r with wr := loadTable r.wr bus n }

theorem Raw.read_write {a d : Nat} (r : Raw a d) (k : BitVec a) (v : BitVec d) :
    (r.write k v).read = mem_write r.read k v := by
  funext x
  simp only [Raw.read, Raw.write, mem_write, Std.TreeMap.getElem?_insert]
  by_cases h : x = k
  · subst h; simp
  · have hk : ¬ k = x := fun e => h e.symm
    simp [hk, h]

theorem loadTable_get {d bw : Nat} (t : Std.TreeMap Nat (BitVec d)) (bus : BitVec bw) (n j : Nat) :
    (loadTable t bus n)[j]? = if j < n then some (busEntry d bus j) else t[j]? := by
  induction n with
  | zero => simp [loadTable]
  | succ n ih =>
    have hs : loadTable t bus (n + 1) = (loadTable t bus n).insert n (busEntry d bus n) := by
      simp [loadTable, List.range_succ, List.foldl_append]
    rw [hs, Std.TreeMap.getElem?_insert, ih]
    by_cases hj : j = n
    · subst hj; simp
    · have hc : compare n j ≠ .eq := by rw [Ne, Nat.compare_eq_eq]; omega
      by_cases hl : j < n
      · have : j < n + 1 := by omega
        simp [hc, hl, this]
      · have : ¬ j < n + 1 := by omega
        simp [hc, hl, this]

theorem Raw.read_load {a d bw : Nat} (r : Raw a d) (bus : BitVec bw) (n : Nat) :
    (r.load bus n).read = mem_load r.read bus n := by
  funext x
  simp only [Raw.read, Raw.load, mem_load, loadTable_get, busEntry]
  by_cases h : x.toNat < n <;> simp [h]

end LMem

/-- A memory of `2 ^ a` words of `d` bits, as data (module header): `LMem.Raw` taken up to equal
reads. -/
def LMem (a d : Nat) : Type := Quot (fun r s : LMem.Raw a d => r.read = s.read)

namespace LMem

/-- The memory that reads `f`, with no word written (the power-on image, a ROM, a restored
checkpoint, the certificate model's next image). -/
def ofFn {a d : Nat} (f : BitVec a → BitVec d) : LMem a d := Quot.mk _ ⟨f, ∅⟩

instance {a d : Nat} : Inhabited (LMem a d) := ⟨ofFn fun _ => 0#d⟩

/-- The word at address `x`. -/
def read {a d : Nat} (m : LMem a d) (x : BitVec a) : BitVec d :=
  Quot.lift (fun r : Raw a d => r.read x) (fun _ _ h => congrFun h x) m

/-- `v` written at `k`. -/
def write {a d : Nat} (m : LMem a d) (k : BitVec a) (v : BitVec d) : LMem a d :=
  Quot.lift (fun r : Raw a d => (Quot.mk _ (r.write k v) : LMem a d))
    (fun r s h => Quot.sound (by simp only [Raw.read_write, h])) m

/-- A byte-enable write: SemanticPrimitives' `mem_write_be`, the old word read once at `k`. -/
def writeBE {a d be : Nat} (m : LMem a d) (k : BitVec a) (v : BitVec d) (bev : BitVec be)
    (byte_w : Nat) : LMem a d :=
  m.write k (masked_word_update (m.read k) v bev byte_w)

/-- A whole-array load of entries `0 .. n-1` from `bus` (WholeArray's `mem_load`). -/
def load {a d bw : Nat} (m : LMem a d) (bus : BitVec bw) (n : Nat) : LMem a d :=
  Quot.lift (fun r : Raw a d => (Quot.mk _ (r.load bus n) : LMem a d))
    (fun r s h => Quot.sound (by simp only [Raw.read_load, h])) m

/-! ### The enable-gated forms the model's let chain calls

The model's let chain writes a mux as a call (`lmux`, finding AC in LegacyFast), which evaluates
both arms. A write evaluated when its enable is off would insert into the table for nothing, so a
memory node calls one of these instead: the table changes only when the enable is on. Each is
`noinline` for the reason `lmux` is: inlined into a long let chain, its `if` would become a join
point nested in the previous one. -/

@[noinline] def writeIf {a d : Nat} (c : Bool) (m : LMem a d) (k : BitVec a) (v : BitVec d) :
    LMem a d :=
  if c then m.write k v else m

@[noinline] def writeBEIf {a d be : Nat} (c : Bool) (m : LMem a d) (k : BitVec a) (v : BitVec d)
    (bev : BitVec be) (byte_w : Nat) : LMem a d :=
  if c then m.writeBE k v bev byte_w else m

@[noinline] def loadIf {a d bw : Nat} (c : Bool) (m : LMem a d) (bus : BitVec bw) (n : Nat) :
    LMem a d :=
  if c then m.load bus n else m

/-! ### What each operation reads -/

@[simp] theorem read_ofFn {a d : Nat} (f : BitVec a → BitVec d) : (ofFn f).read = f := by
  funext x
  show (match (∅ : Std.TreeMap Nat (BitVec d))[x.toNat]? with | some v => v | none => f x) = f x
  simp

theorem read_write {a d : Nat} (m : LMem a d) (k : BitVec a) (v : BitVec d) :
    (m.write k v).read = mem_write m.read k v := by
  induction m using Quot.ind with
  | mk r => exact Raw.read_write r k v

theorem read_writeBE {a d be : Nat} (m : LMem a d) (k : BitVec a) (v : BitVec d) (bev : BitVec be)
    (byte_w : Nat) : (m.writeBE k v bev byte_w).read = mem_write_be m.read k v bev byte_w := by
  simp only [writeBE, read_write, mem_write_be, mem_read]

theorem read_load {a d bw : Nat} (m : LMem a d) (bus : BitVec bw) (n : Nat) :
    (m.load bus n).read = mem_load m.read bus n := by
  induction m using Quot.ind with
  | mk r => exact Raw.read_load r bus n

/-- Two memories that read the same at every address are equal. -/
theorem ext {a d : Nat} {m₁ m₂ : LMem a d} (h : m₁.read = m₂.read) : m₁ = m₂ := by
  induction m₁ using Quot.ind with
  | mk r₁ =>
    induction m₂ using Quot.ind with
    | mk r₂ => exact Quot.sound h

/-- The memory that reads what `m` reads is `m`: the certificate model's next image
(`ofFn (memdec ..)`) is the fast model's (`<Top>_next_refines_fast`). -/
@[simp] theorem ofFn_read {a d : Nat} (m : LMem a d) : ofFn m.read = m :=
  ext (read_ofFn _)

theorem writeIf_eq {a d : Nat} (c : Bool) (m : LMem a d) (k : BitVec a) (v : BitVec d) :
    writeIf c m k v = if c then m.write k v else m := rfl

theorem writeBEIf_eq {a d be : Nat} (c : Bool) (m : LMem a d) (k : BitVec a) (v : BitVec d)
    (bev : BitVec be) (byte_w : Nat) :
    writeBEIf c m k v bev byte_w = if c then m.writeBE k v bev byte_w else m := rfl

theorem loadIf_eq {a d bw : Nat} (c : Bool) (m : LMem a d) (bus : BitVec bw) (n : Nat) :
    loadIf c m bus n = if c then m.load bus n else m := rfl

end LMem
