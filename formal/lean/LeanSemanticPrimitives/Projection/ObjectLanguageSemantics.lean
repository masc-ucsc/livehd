/-
  Semantics of the object language: a fuelled evaluator for execution, and an
  inductive relation for the denotation.

  WHY BOTH.  Object programs may diverge (`call` is unrestricted recursion) and
  Lean requires definitions to terminate, so the executable evaluator takes fuel.
  But fuel must not appear in the projection theorems -- a fuel-indexed statement
  would leak an arbitrary constant into the end-to-end correctness claim.  So the
  DENOTATION is the inductive relation `Eval`, every downstream theorem is stated
  with it, and `evalFuel_sound` connects the two.

  `outOfFuel` and `typeError` stay distinct.  Collapsing them into `none` turns a
  specializer bug into "needs more fuel" and hides it.
-/

import LeanSemanticPrimitives.Projection.ObjectLanguage
import LeanSemanticPrimitives.Translation.LGraphModel
import LeanSemanticPrimitives.Translation.FastBV

namespace Projection

/-! ## Bit vectors, as encoded values

`BV` is not a primitive type of `L`.  A bit vector is `ctor bvTag [int w, int v]`,
mirroring `LGraphModel.BV = <width, value>`.  Keeping it an ordinary encoded value
is what lets the object specializer carry bit vectors with no special support.

THE OPERATIONS ARE THE PINNED ONES, NOT A COPY.  `evalPrim`'s bit-vector cases
call `mk_bv`, `bv_bitwise`, `bv_not`, `bv_resize`, `bv_uint` and `bv_bit` from
`Translation/LGraphModel.lean` directly, so the only thing this file supplies is
the REPRESENTATION -- how a `BV` sits inside `Val` -- and not the arithmetic.

That is a deliberate reversal of an earlier draft, which reimplemented the bit
operations over `(Int, Int)` pairs.  The reimplementation was not equivalent:
its `bvBitAt` masked an operand by the RESULT width where `bv_bit` masks by the
operand's OWN width, so the two disagreed on any bit vector not already reduced
modulo its own width (`ctor bvTag [int 2, int 7]` against a 4-bit operand is the
smallest case).  Normalisation happens to be an invariant of the shared
semantics, so the divergence was unreachable through `interpretDesign` -- but it
was reachable through `evalPrim`, it would have had to be excluded by hypothesis
in every operator bridge, and it is exactly the kind of quiet fork that
Milestone 0 pinned the semantics to prevent.  Calling the pinned functions costs
one import and makes each bridge lemma `rfl`.

The import is `Translation/LGraphModel` only -- no Mathlib, so the library still
builds in seconds.  `ObjectLanguage.lean`, which merely NAMES the primitives,
stays free of it. -/

/-- Reserved tag for encoded bit vectors.  High, to stay clear of the small tags
`Encoding.lean` gives to `Term`/`Program` constructors and the 100-121 block
`DesignEncoding.lean`/`RuntimeEncoding.lean` use for the hardware domain. -/
def bvTag : Nat := 1000

@[inline] def mkBV (w v : Int) : Val := .ctor bvTag [.int w, .int v]

/-- A `BV` as an object value.  `RuntimeEncoding.encBV` is this function; the
runtime encoding of a bit vector is not a translation but a retyping. -/
@[inline] def ofBV (b : BV) : Val := mkBV (Int.ofNat b.width) b.value

/-- …and back.  A negative width is rejected rather than clamped: `BV.width` is
a `Nat`, so a negative one is junk in `Val`, not a bit vector of some width. -/
@[inline] def asBV : Val → Option BV
  | .ctor t [.int w, .int v] => if t = bvTag then (if 0 ≤ w then some ⟨w.toNat, v⟩ else none) else none
  | _                        => none

@[simp] theorem asBV_ofBV (b : BV) : asBV (ofBV b) = some b := by
  simp [asBV, ofBV, mkBV]

/-- A width argument arrives as an `Int` (everything in `L` counts in `Int`);
this is the single place it becomes the `Nat` the hardware model wants. -/
@[inline] def widthOf (w : Int) : Nat := w.toNat

/-! ## Finite memory images, as first-order data

The tag and the two-field shape are shared with `Projection.MemImg`, which cannot
be imported here without a cycle -- `MemImage` sits above this file.  The walker
below therefore works on the ENCODED form directly: a cons chain of `BV` values
and a default word, both inside the value.  There is no index into an external
`Int → BV` table anywhere in it. -/

/-- Constructor tag of an encoded memory image.  Kept equal to
`Projection.MemImg.tagMemImg`, and `MemImage.lean` proves the two agree. -/
def memImgTag : Nat := 124

/-- Walk an encoded word list.  Stops at the end of the chain, so a negative or
out-of-range address terminates and yields the default. -/
def valMemWalk : Val → BV → Int → BV
  | .cons a rest, d, x => if x = 0 then (asBV a).getD d else valMemWalk rest d (x - 1)
  | _,            d, _ => d

/-- **The representation gate.**  Every element of an encoded word chain must be
a `BV`, and the chain must be nil-terminated.

This is not decoration.  `valMemWalk` uses `(asBV a).getD d`, so WITHOUT this
check a non-`BV` word is silently read as the DEFAULT -- an image that
`decMemImg` rejects would still answer `.ok` with a plausible-looking word.
Measured before the gate existed: `ctor 124 [cons (int 5) nil, ofBV 7]` gave
`decMemImg = none` and `evalPrim .memRead = .ok (BV 32 7)`.  Erasing a malformed
word into a valid-looking memory is exactly what must not happen. -/
def valAllBV : Val → Bool
  | .nil         => true
  | .cons a rest => (asBV a).isSome && valAllBV rest
  | _            => false

/-! ## Memory images as balanced trees

An image can also be a TREE: `.ctor memTreeTag [t, dv, int n, int h]`. Its `n` words sit at the
leaves of a binary tree `t` of height `h` (`MemTree.height n`, the least `h` with `n ≤ 2 ^ h`);
`dv` is the default word. An inner node is `cons l r`. Word `x` sits at the path of `x`'s bits
from bit 0 up: a clear bit goes to `l`, a set bit to `r`. A subtree that holds no word is one
leaf, the default. A read or a write walks `h` levels, where a chain costs the whole table.

`MemImage` builds trees (`encMemImg` of an image with `tree := true`; the fp engine's knob
`fpmem:tree`), proves that the three primitives give a chain's answers on them, and proves that
a tree the codec or a write builds holds only bit vectors. The whole-table check moves to where
a tree is built (`MemTree.ofChain?`, which refuses a chain with a non-`BV` word). -/

/-- Constructor tag of a tree image (`MemImage`'s `encMemImg` with `tree := true`). -/
def memTreeTag : Nat := 127

namespace MemTree

/-- The height of a tree that holds `n` words: the least `h` with `n ≤ 2 ^ h`. -/
def height (n : Nat) : Nat := if n ≤ 1 then 0 else (n - 1).log2 + 1

/-- The leaf at word `x` of a tree of height `h`: bit 0 of `x` picks the subtree, and the walk
goes on with `x / 2`. A leaf met early (a subtree with no words) is the answer. -/
def get : Val → Nat → Nat → Val
  | t, _, 0 => t
  | .cons l r, x, h + 1 => if x % 2 = 0 then get l (x / 2) h else get r (x / 2) h
  | t, _, _ + 1 => t

/-- The tree with the leaf at word `x` replaced by `v`: the path to it is copied, the rest
shared. -/
def set : Val → Nat → Val → Nat → Val
  | _, _, v, 0 => v
  | .cons l r, x, v, h + 1 =>
    if x % 2 = 0 then .cons (set l (x / 2) v h) r else .cons l (set r (x / 2) v h)
  | t, _, _, _ + 1 => t

/-- The tree of height `h` whose word `k` is `g k` (`none` past the last word; `pad` at a leaf
with no word, and as the whole of a subtree with none). The specification; `bldA` is the
same tree from an array. -/
def bld (g : Nat → Option Val) (pad : Val) : Nat → Val
  | 0 => (g 0).getD pad
  | h + 1 =>
    match g 0 with
    | none => pad
    | some _ => .cons (bld (fun k => g (2 * k)) pad h) (bld (fun k => g (2 * k + 1)) pad h)

/-- `bld` from an array: word `k` of the subtree at `s` with stride `st` is `a[s + st * k]`
(`bldA_eq`). Each word is visited once. -/
def bldA (a : Array Val) (pad : Val) (s st : Nat) : Nat → Val
  | 0 => a.getD s pad
  | h + 1 =>
    if s < a.size then .cons (bldA a pad s (2 * st) h) (bldA a pad (s + st) (2 * st) h) else pad

end MemTree

/-- The read on a tree image (`valMemRead`'s tree case): the default word must be a `BV`; an
enabled read in range walks to its word, which must be a `BV`; out of range it is the default;
a disabled read is zero. -/
def memTreeRead (w : Nat) (tr dv : Val) (n h : Int) (av env : BV) : Option BV :=
  match asBV dv with
  | none => none
  | some d =>
    if bv_nonzero env then
      if 0 ≤ bv_uint av ∧ bv_uint av < n then
        (asBV (MemTree.get tr (bv_uint av).toNat h.toNat)).map (bv_resize w)
      else some (bv_resize w d)
    else some (mk_bv w 0)

/-- The read, on an encoded image.  `none` is a genuine malformed-operand
answer: a wrong tag, a wrong field count, a non-`BV` where one is required, or a
word chain that is not entirely `BV`s. A tree image (`memTreeTag`) is read by
`memTreeRead`. -/
def valMemRead (w : Nat) (img a en : Val) : Option BV :=
  match img, asBV a, asBV en with
  | .ctor t [ws, dv], some av, some env =>
      if t = memImgTag && valAllBV ws then
        (asBV dv).map (fun d =>
          if bv_nonzero env then bv_resize w (valMemWalk ws d (bv_uint av)) else mk_bv w 0)
      else none
  | .ctor t [tr, dv, .int n, .int h], some av, some env =>
      if t = memTreeTag then memTreeRead w tr dv n h av env else none
  | _, _, _ => none

/-- Length of an encoded word chain. -/
def valLen : Val → Nat
  | .cons _ rest => valLen rest + 1
  | _            => 0

/-- The address is one the chain actually holds.  This is the ADMISSION
condition for an enabled write: the reference memory is total over the integers,
a finite table is not, and an out-of-range enabled write is refused rather than
dropped. -/
def valInRange (ws : Val) (x : Int) : Bool :=
  decide (0 ≤ x) && decide (x.toNat < valLen ws)

/-- Replace one word of an encoded chain.  Out of range the chain is returned
unchanged; the caller refuses that case for an enabled write. -/
def valMemSet : Val → Int → BV → Val
  | .cons a rest, x, v => if x = 0 then .cons (ofBV v) rest else .cons a (valMemSet rest (x - 1) v)
  | other,        _, _ => other

/-- The plain write on a tree image (`valMemWrite`'s tree case): the default word must be a `BV`;
an enabled write in range replaces its word (one path copied); an enabled write out of range is
refused; a disabled write returns the image itself. -/
def memTreeWrite (img tr dv : Val) (n h : Int) (av dval enval : BV) : Option Val :=
  match asBV dv with
  | none => none
  | some _ =>
    if bv_nonzero enval then
      if 0 ≤ bv_uint av ∧ bv_uint av < n then
        some (.ctor memTreeTag
          [MemTree.set tr (bv_uint av).toNat (ofBV dval) h.toNat, dv, .int n, .int h])
      else none
    else some img

/-- The byte-enabled write on a tree image (`valMemWriteBE`'s tree case): as `memTreeWrite`, the
masked word computed against the word at the address, which must be a `BV`. -/
def memTreeWriteBE (w : Nat) (img tr dv : Val) (n h : Int) (av dval bval : BV) (bw : Nat) :
    Option Val :=
  match asBV dv with
  | none => none
  | some _ =>
    if bv_nonzero bval then
      if 0 ≤ bv_uint av ∧ bv_uint av < n then
        (asBV (MemTree.get tr (bv_uint av).toNat h.toNat)).map fun old =>
          .ctor memTreeTag
            [MemTree.set tr (bv_uint av).toNat (ofBV (cert_masked_update w old dval bval bw))
               h.toNat, dv, .int n, .int h]
      else none
    else some img

/-- The PLAIN write, on an encoded image.

The same three answers as the byte-enabled write -- a disabled write is a
no-op, an enabled in-range write updates, an enabled OUT-OF-RANGE write is
REFUSED -- and two deliberate differences:

  * the enable is `bv_nonzero`, the whole operand, not bit `i / byte_w` of it;
  * the datum is stored RAW, with no masked update and no `mk_bv`.

The image's default is still required to be a `BV`, so a malformed image is
refused exactly as it is for the byte-enabled write, even though the plain
write never reads the default. -/
def valMemWrite (img a d en : Val) : Option Val :=
  match img, asBV a, asBV d, asBV en with
  | .ctor t [ws, dv], some av, some dval, some enval =>
      if t = memImgTag && valAllBV ws then
        match asBV dv with
        | none   => none
        | some _ =>
          if bv_nonzero enval then
            (if valInRange ws (bv_uint av) then
               some (.ctor memImgTag [valMemSet ws (bv_uint av) dval, dv])
             else none)
          else some img
      else none
  | .ctor t [tr, dv, .int n, .int h], some av, some dval, some enval =>
      if t = memTreeTag then memTreeWrite img tr dv n h av dval enval else none
  | _, _, _, _ => none

/-- The byte-enabled write, on an encoded image.

  * a DISABLED write is a no-op and is admitted;
  * an ENABLED write is admitted only when the address is in range, and answers
    `none` otherwise -- it is not silently dropped;
  * the masked word is computed against the CURRENT contents at that address,
    exactly as `cert_mem_write_be` does.

The same representation gate as the read applies: a chain that is not entirely
`BV`s is refused. -/
def valMemWriteBE (w : Nat) (img a d bev : Val) (bw : Nat) : Option Val :=
  match img, asBV a, asBV d, asBV bev with
  | .ctor t [ws, dv], some av, some dval, some bval =>
      if t = memImgTag && valAllBV ws then
        match asBV dv with
        | none      => none
        | some dflt =>
          if bv_nonzero bval then
            (if valInRange ws (bv_uint av) then
               some (.ctor memImgTag
                 [valMemSet ws (bv_uint av)
                    (cert_masked_update w (valMemWalk ws dflt (bv_uint av)) dval bval bw), dv])
             else none)
          else some img
      else none
  | .ctor t [tr, dv, .int n, .int h], some av, some dval, some bval =>
      if t = memTreeTag then memTreeWriteBE w img tr dv n h av dval bval bw else none
  | _, _, _, _ => none

/-! ## Primitive evaluation

The ONLY place a primitive is interpreted.  Adding a primitive touches this
function and its correctness lemma -- never the specializer, whose `prim` rule is
generic over `p` (see `PartialEvaluator.lean`). -/

/-- A cons chain as a list, and back.  `mkCtorP`/`ctorFieldsP` move between the
two representations of "several values": `ctor`'s field list, which is a Lean
`List` inside the value, and a cons chain, which is what a program in `L` can
actually walk. -/
def valList : Val → Option (List Val)
  | .nil      => some []
  | .cons a b => (valList b).map (a :: ·)
  | _         => none

def listVal : List Val → Val
  | []      => .nil
  | v :: vs => .cons v (listVal vs)

def evalPrim (p : Prim) (vs : List Val) : Except String Val :=
  match p, vs with
  | .addI, [.int a, .int b] => .ok (.int (a + b))
  | .subI, [.int a, .int b] => .ok (.int (a - b))
  | .mulI, [.int a, .int b] => .ok (.int (a * b))
  | .divI, [.int a, .int b] => .ok (.int (if b = 0 then 0 else a / b))
  | .modI, [.int a, .int b] => .ok (.int (if b = 0 then 0 else a % b))
  | .ltI,  [.int a, .int b] => .ok (.bool (a < b))
  | .leI,  [.int a, .int b] => .ok (.bool (a ≤ b))
  | .eqI,  [.int a, .int b] => .ok (.bool (a = b))
  | .andB, [.bool a, .bool b] => .ok (.bool (a && b))
  | .orB,  [.bool a, .bool b] => .ok (.bool (a || b))
  | .notB, [.bool a]          => .ok (.bool (!a))
  | .isNil, [v] => .ok (.bool (match v with | .nil => true | _ => false))
  | .hd, [.cons a _] => .ok a
  | .tl, [.cons _ d] => .ok d
  | .consP, [a, d]   => .ok (.cons a d)
  | .eqV, [a, b]     => .ok (.bool (Val.beq a b))
  | .mkCtorP, [.int k, l] =>
      if 0 ≤ k then
        match valList l with
        | some fs => .ok (.ctor k.toNat fs)
        | none    => .error "mkCtor: fields are not a list"
      else .error "mkCtor: negative tag"
  | .ctorTagP,    [.ctor t _]  => .ok (.int (Int.ofNat t))
  | .ctorFieldsP, [.ctor _ fs] => .ok (listVal fs)
  | .memWriteBE, [.int w, img, a, d, bev, .int bw] =>
      match valMemWriteBE (widthOf w) img a d bev (widthOf bw) with
      | some v => .ok v
      | none   => .error "memWriteBE: malformed image, bad operand, or out-of-range enabled write"
  | .memWrite, [img, a, d, en] =>
      match valMemWrite img a d en with
      | some v => .ok v
      | none   => .error "memWrite: malformed image, bad operand, or out-of-range enabled write"
  | .memRead, [.int w, img, a, en] =>
      match valMemRead (widthOf w) img a en with
      | some b => .ok (ofBV b)
      | none   => .error "memRead: malformed image or operand"
  | .bvMk,    [.int w, .int v] => .ok (ofBV (mk_bv (widthOf w) v))
  | .bvWidth, [v] => match asBV v with
                     | some b => .ok (.int (Int.ofNat b.width))
                     | none   => .error "bvWidth: not a BV"
  | .bvUint,  [v] => match asBV v with
                     | some b => .ok (.int (bv_uint b))
                     | none   => .error "bvUint: not a BV"
  | .bvBit,   [v, .int i] => match asBV v with
                             | some b => .ok (.bool (0 ≤ i && bv_bit b i.toNat))
                             | none   => .error "bvBit: not a BV"
  | .bvAnd, [.int w, a, b] => match asBV a, asBV b with
                              | some x, some y => .ok (ofBV (bv_bitwise (widthOf w) (· && ·) x y))
                              | _, _ => .error "bvAnd: not a BV"
  | .bvOr,  [.int w, a, b] => match asBV a, asBV b with
                              | some x, some y => .ok (ofBV (bv_bitwise (widthOf w) (· || ·) x y))
                              | _, _ => .error "bvOr: not a BV"
  | .bvXor, [.int w, a, b] => match asBV a, asBV b with
                              | some x, some y => .ok (ofBV (bv_bitwise (widthOf w) xor x y))
                              | _, _ => .error "bvXor: not a BV"
  | .bvNot, [.int w, a] => match asBV a with
                           | some x => .ok (ofBV (bv_not (widthOf w) x))
                           | none   => .error "bvNot: not a BV"
  | .bvResize, [.int w, a] => match asBV a with
                              | some x => .ok (ofBV (bv_resize (widthOf w) x))
                              | none   => .error "bvResize: not a BV"
  | .bvSra, [.int w, a, b] => match asBV a, asBV b with
                              | some x, some s => .ok (ofBV (bv_sra (widthOf w) x s))
                              | _, _ => .error "bvSra: not a BV"
  | .bvGetMask, [.int w, a, b] => match asBV a, asBV b with
                                  | some x, some m => .ok (ofBV (bv_get_mask (widthOf w) x m))
                                  | _, _ => .error "bvGetMask: not a BV"
  | .bvSint, [a] => match asBV a with
                    | some x => .ok (.int (bv_sint x))
                    | none   => .error "bvSint: not a BV"
  | .bvShl, [.int w, a, b] => match asBV a, asBV b with
                              | some x, some s => .ok (ofBV (bv_shl_step (widthOf w) x s))
                              | _, _ => .error "bvShl: not a BV"
  | p, vs =>
      if vs.length = p.arity then
        .error s!"primitive {repr p}: operand types do not match"
      else
        .error s!"primitive {repr p}: expected {p.arity} operands, got {vs.length}"

/-! ## `caseT` alternative selection

Pinned down rather than left implicit, because each choice is a place a
specializer and an evaluator can silently disagree:

* **duplicate tags** -- the FIRST matching alternative wins;
* **missing branch** -- a `typeError`, never a silent default;
* **arity mismatch** between the scrutinee's field count and the alternative's
  `arity` -- a `typeError`.
-/

def findAlt : List Alt → Nat → Option Alt
  | [],      _   => none
  | a :: as, tag => if a.tag = tag then some a else findAlt as tag

/-! ## The fuelled evaluator -/

inductive EvalResult where
  | value     : Val → EvalResult
  | outOfFuel : EvalResult
  | typeError : String → EvalResult
  deriving Inhabited, Repr, BEq

mutual

/-- Evaluate a term.  Each `call`, and each recursive descent, consumes fuel.

Function bodies are evaluated in a FRESH environment holding exactly the
arguments (`var i` = argument `i`).  The language is first order: there are no
closures, so nothing is captured from the caller. -/
def evalFuel : Nat → Program → Env → Term → EvalResult
  | 0,     _, _, _ => .outOfFuel
  | n + 1, P, ρ, t =>
    match t with
    | .lit v   => .value v
    | .var i   => match ρ[i]? with
                  | some v => .value v
                  | none   => .typeError s!"unbound de Bruijn index {i}"
    | .letIn e b =>
      match evalFuel n P ρ e with
      | .value v     => evalFuel n P (v :: ρ) b
      | .outOfFuel   => .outOfFuel
      | .typeError m => .typeError m
    | .ite c a b =>
      match evalFuel n P ρ c with
      | .value (.bool true)  => evalFuel n P ρ a
      | .value (.bool false) => evalFuel n P ρ b
      | .value _             => .typeError "ite: condition is not a Bool"
      | .outOfFuel           => .outOfFuel
      | .typeError m         => .typeError m
    | .prim p ts =>
      match evalFuelList n P ρ ts with
      | .inl vs => match evalPrim p vs with
                   | .ok v    => .value v
                   | .error m => .typeError m
      | .inr .outOfFuel     => .outOfFuel
      | .inr (.typeError m) => .typeError m
      | .inr (.value _)     => .typeError "internal: list result was a value"
    | .ctorT k ts =>
      match evalFuelList n P ρ ts with
      | .inl vs             => .value (.ctor k vs)
      | .inr .outOfFuel     => .outOfFuel
      | .inr (.typeError m) => .typeError m
      | .inr (.value _)     => .typeError "internal: list result was a value"
    | .caseT s alts =>
      match evalFuel n P ρ s with
      | .value (.ctor tag vs) =>
        match findAlt alts tag with
        | none   => .typeError s!"caseT: no alternative for tag {tag}"
        | some a =>
          if a.arity = vs.length then evalFuel n P (vs ++ ρ) a.body
          else .typeError s!"caseT: tag {tag} arity {a.arity} but {vs.length} fields"
      | .value _     => .typeError "caseT: scrutinee is not a constructor"
      | .outOfFuel   => .outOfFuel
      | .typeError m => .typeError m
    | .call f ts =>
      match evalFuelList n P ρ ts with
      | .inl vs =>
        match P.fn f with
        | none    => .typeError s!"call: no function {f}"
        | some fd =>
          if fd.arity = vs.length then evalFuel n P vs fd.body
          else .typeError s!"call: function {f} arity {fd.arity} but {vs.length} args"
      | .inr .outOfFuel     => .outOfFuel
      | .inr (.typeError m) => .typeError m
      | .inr (.value _)     => .typeError "internal: list result was a value"

/-- Evaluate an argument list left to right, short-circuiting on the first
non-value result.

Fuel discipline: `evalFuel (n+1)` hands `n` to this function, and this function
hands the SAME `n` to each element.  So everything reachable below fuel `n+1`
runs at fuel `≤ n`, which is what makes strong induction on fuel work in
`evalFuel_sound`.  (Passing `n+1` back to `evalFuel` here would still terminate,
but the soundness induction would have no decreasing measure to hang on.) -/
def evalFuelList : Nat → Program → Env → List Term → Sum (List Val) EvalResult
  | _, _, _, []      => .inl []
  | n, P, ρ, t :: ts =>
    match evalFuel n P ρ t with
    | .value v     => match evalFuelList n P ρ ts with
                      | .inl vs => .inl (v :: vs)
                      | .inr r  => .inr r
    | .outOfFuel   => .inr .outOfFuel
    | .typeError m => .inr (.typeError m)

end

/-! ## The denotation

The relation every projection theorem is stated against.  No fuel appears here. -/

mutual

inductive Eval (P : Program) : Env → Term → Val → Prop where
  | lit   : Eval P ρ (.lit v) v
  | var   : ρ[i]? = some v → Eval P ρ (.var i) v
  | letIn : Eval P ρ e v₁ → Eval P (v₁ :: ρ) b v → Eval P ρ (.letIn e b) v
  | iteT  : Eval P ρ c (.bool true)  → Eval P ρ a v → Eval P ρ (.ite c a b) v
  | iteF  : Eval P ρ c (.bool false) → Eval P ρ b v → Eval P ρ (.ite c a b) v
  | prim  : EvalList P ρ ts vs → evalPrim p vs = .ok v → Eval P ρ (.prim p ts) v
  | ctorT : EvalList P ρ ts vs → Eval P ρ (.ctorT k ts) (.ctor k vs)
  | caseT : Eval P ρ s (.ctor tag vs) → findAlt alts tag = some a →
            a.arity = vs.length → Eval P (vs ++ ρ) a.body v →
            Eval P ρ (.caseT s alts) v
  | call  : EvalList P ρ ts vs → P.fn f = some fd → fd.arity = vs.length →
            Eval P vs fd.body v → Eval P ρ (.call f ts) v

inductive EvalList (P : Program) : Env → List Term → List Val → Prop where
  | nil  : EvalList P ρ [] []
  | cons : Eval P ρ t v → EvalList P ρ ts vs → EvalList P ρ (t :: ts) (v :: vs)

end

/-! ## Soundness of the executable evaluator against the denotation -/

/-- The list case is *derived* at each fuel level rather than co-inducted with the
term case.  `evalFuelList n` calls `evalFuel n` at the SAME fuel, so a joint
induction on fuel has no decreasing measure; but given the term property at `n`,
the list property at `n` follows by ordinary induction on the list.

The recurring `split at h <;> try contradiction` idiom discharges every arm that
returned a non-`value` result: there `h` equates two distinct constructors.
`contradiction` is the right closer because it fires on exactly that and nothing
else.  `simp` is not -- in the surviving arm it half-solves (`Sum.inl xs =
Sum.inl ys` becomes `xs = ys`) instead of failing, so `try` cannot back it out;
and `cases` is not, because in that arm `h` is a real hypothesis it would
consume.  (`Sum.noConfusion` is unusable here for an unrelated reason: `Sum`
lives in `Type u`, so its `noConfusion` cannot be applied at `Eq.{1}`.) -/
theorem evalFuelList_sound_of (n : Nat) (P : Program)
    (h : ∀ ρ t v, evalFuel n P ρ t = .value v → Eval P ρ t v) :
    ∀ ρ ts vs, evalFuelList n P ρ ts = .inl vs → EvalList P ρ ts vs := by
  intro ρ ts
  induction ts with
  | nil =>
    intro vs hv
    simp only [evalFuelList] at hv
    cases hv
    exact .nil
  | cons t ts ih =>
    intro vs hv
    simp only [evalFuelList] at hv
    split at hv <;> try contradiction
    rename_i v' hev
    split at hv <;> try contradiction
    rename_i vs' hvs
    cases hv
    exact .cons (h ρ t v' hev) (ih vs' hvs)

/-- Soundness of the executable evaluator against the denotation.

Note the shape: this is only *partial* correctness -- it says nothing about
programs that run out of fuel or fail.  That is sufficient here because the
hardware interpreter is total on a well-formed design, which is discharged
separately, and because every projection theorem is conditioned on the
specializer having produced a value. -/
theorem evalFuel_sound :
    ∀ (n : Nat) (P : Program) (ρ : Env) (t : Term) (v : Val),
      evalFuel n P ρ t = .value v → Eval P ρ t v := by
  intro n
  induction n with
  | zero =>
    intro P ρ t v h
    simp only [evalFuel] at h
    contradiction
  | succ n ih =>
    intro P ρ t v h
    -- the list property at THIS fuel, from the term property at this fuel
    have hlist := evalFuelList_sound_of n P (ih P)
    cases t with
    | lit v' =>
      simp only [evalFuel] at h
      cases h
      exact .lit
    | var i =>
      simp only [evalFuel] at h
      split at h <;> try contradiction
      rename_i v' hlk
      cases h
      exact .var hlk
    | letIn e b =>
      simp only [evalFuel] at h
      split at h <;> try contradiction
      rename_i v₁ he
      exact .letIn (ih P ρ e v₁ he) (ih P (v₁ :: ρ) b v h)
    | ite c a b =>
      simp only [evalFuel] at h
      split at h <;> try contradiction
      · rename_i hc; exact .iteT (ih P ρ c _ hc) (ih P ρ a v h)
      · rename_i hc; exact .iteF (ih P ρ c _ hc) (ih P ρ b v h)
    | prim p ts =>
      simp only [evalFuel] at h
      split at h <;> try contradiction
      rename_i vs hvs
      split at h <;> try contradiction
      rename_i v' hp
      cases h
      exact .prim (hlist ρ ts vs hvs) hp
    | ctorT k ts =>
      simp only [evalFuel] at h
      split at h <;> try contradiction
      rename_i vs hvs
      cases h
      exact .ctorT (hlist ρ ts vs hvs)
    | caseT sc alts =>
      simp only [evalFuel] at h
      split at h <;> try contradiction
      rename_i tag vs hs
      split at h <;> try contradiction
      rename_i a ha
      split at h <;> try contradiction
      rename_i har
      exact .caseT (ih P ρ sc _ hs) ha har (ih P (vs ++ ρ) a.body v h)
    | call f ts =>
      simp only [evalFuel] at h
      split at h <;> try contradiction
      rename_i vs hvs
      split at h <;> try contradiction
      rename_i fd hfd
      split at h <;> try contradiction
      rename_i har
      exact .call (hlist ρ ts vs hvs) hfd har (ih P vs fd.body v h)

/-! ## Fuel monotonicity, and completeness against the denotation

`evalFuel_sound` says the evaluator only ever reports true results.  These two
say it reports ALL of them, given enough fuel -- which is what lets a theorem
stated with `evalFuel` on the hypothesis side be restated with `Eval`.

Monotonicity comes first because completeness combines sub-derivations that
terminate at different fuels, and has to lift them all to one bound. -/

theorem evalFuelList_mono_of (n m : Nat) (P : Program)
    (h : ∀ ρ t v, evalFuel n P ρ t = .value v → evalFuel m P ρ t = .value v) :
    ∀ ρ ts vs, evalFuelList n P ρ ts = .inl vs → evalFuelList m P ρ ts = .inl vs := by
  intro ρ ts
  induction ts with
  | nil => intro vs hv; simpa [evalFuelList] using hv
  | cons t ts ih =>
      intro vs hv
      simp only [evalFuelList] at hv ⊢
      split at hv <;> try contradiction
      rename_i v' hev
      rw [h ρ t v' hev]
      split at hv <;> try contradiction
      rename_i vs' hvs
      rw [ih vs' hvs]
      exact hv

theorem evalFuel_mono : ∀ (n m : Nat) (P : Program) (ρ : Env) (t : Term) (v : Val),
    n ≤ m → evalFuel n P ρ t = .value v → evalFuel m P ρ t = .value v := by
  intro n
  induction n with
  | zero => intro m P ρ t v _ h; simp [evalFuel] at h
  | succ n ih =>
      intro m P ρ t v hle h
      cases m with
      | zero => omega
      | succ m' =>
        have hstep : ∀ ρ t v, evalFuel n P ρ t = .value v → evalFuel m' P ρ t = .value v :=
          fun ρ t v hh => ih m' P ρ t v (by omega) hh
        have hlist := evalFuelList_mono_of n m' P hstep
        cases t with
        | lit w => simpa [evalFuel] using h
        | var i => simpa [evalFuel] using h
        | letIn e b =>
            simp only [evalFuel] at h ⊢
            split at h <;> try contradiction
            rename_i v₁ he
            rw [hstep ρ e v₁ he]
            exact hstep _ b v h
        | ite c a b =>
            simp only [evalFuel] at h ⊢
            split at h <;> try contradiction
            · rename_i hcv; rw [hstep ρ c _ hcv]; exact hstep _ a v h
            · rename_i hcv; rw [hstep ρ c _ hcv]; exact hstep _ b v h
        | prim p ts =>
            simp only [evalFuel] at h ⊢
            split at h <;> try contradiction
            rename_i vs hvs
            rw [hlist ρ ts vs hvs]
            exact h
        | ctorT k ts =>
            simp only [evalFuel] at h ⊢
            split at h <;> try contradiction
            rename_i vs hvs
            rw [hlist ρ ts vs hvs]
            exact h
        | caseT s alts =>
            simp only [evalFuel] at h ⊢
            split at h <;> try contradiction
            rename_i tag vs hs
            split at h <;> try contradiction
            rename_i a ha
            split at h <;> try contradiction
            rename_i har
            -- collect every sub-fact first, then rewrite the goal in ONE `simp`:
            -- rewriting one at a time exposes matches that must iota-reduce
            -- before the next rewrite can match
            simp only [hstep ρ s _ hs, ha, if_pos har]
            exact hstep _ a.body v h
        | call f ts =>
            simp only [evalFuel] at h ⊢
            split at h <;> try contradiction
            rename_i vs hvs
            split at h <;> try contradiction
            rename_i fd hfd
            split at h <;> try contradiction
            rename_i har
            simp only [hlist ρ ts vs hvs, if_pos har]
            exact hstep _ fd.body v h

mutual

theorem evalFuel_complete {P : Program} : ∀ {ρ : Env} {t : Term} {v : Val},
    Eval P ρ t v → ∃ n, evalFuel n P ρ t = .value v
  | _, _, _, .lit => ⟨1, by simp [evalFuel]⟩
  | _, _, _, .var hv => ⟨1, by simp [evalFuel, hv]⟩
  | _, _, _, .letIn he hb => by
      obtain ⟨n₁, h₁⟩ := evalFuel_complete he
      obtain ⟨n₂, h₂⟩ := evalFuel_complete hb
      refine ⟨max n₁ n₂ + 1, ?_⟩
      simp only [evalFuel]
      rw [evalFuel_mono n₁ _ _ _ _ _ (by omega) h₁]
      exact evalFuel_mono n₂ _ _ _ _ _ (by omega) h₂
  | _, _, _, .iteT hc ha => by
      obtain ⟨n₁, h₁⟩ := evalFuel_complete hc
      obtain ⟨n₂, h₂⟩ := evalFuel_complete ha
      refine ⟨max n₁ n₂ + 1, ?_⟩
      simp only [evalFuel]
      rw [evalFuel_mono n₁ _ _ _ _ _ (by omega) h₁]
      exact evalFuel_mono n₂ _ _ _ _ _ (by omega) h₂
  | _, _, _, .iteF hc hb => by
      obtain ⟨n₁, h₁⟩ := evalFuel_complete hc
      obtain ⟨n₂, h₂⟩ := evalFuel_complete hb
      refine ⟨max n₁ n₂ + 1, ?_⟩
      simp only [evalFuel]
      rw [evalFuel_mono n₁ _ _ _ _ _ (by omega) h₁]
      exact evalFuel_mono n₂ _ _ _ _ _ (by omega) h₂
  | _, _, _, .prim hts hp => by
      obtain ⟨n₁, h₁⟩ := evalFuelList_complete hts
      exact ⟨n₁ + 1, by simp only [evalFuel, h₁, hp]⟩
  | _, _, _, .ctorT hts => by
      obtain ⟨n₁, h₁⟩ := evalFuelList_complete hts
      exact ⟨n₁ + 1, by simp only [evalFuel, h₁]⟩
  | _, _, _, .caseT hs hf har hb => by
      obtain ⟨n₁, h₁⟩ := evalFuel_complete hs
      obtain ⟨n₂, h₂⟩ := evalFuel_complete hb
      refine ⟨max n₁ n₂ + 1, ?_⟩
      simp only [evalFuel]
      simp only [evalFuel_mono n₁ (max n₁ n₂) _ _ _ _ (Nat.le_max_left _ _) h₁, hf, if_pos har]
      exact evalFuel_mono n₂ (max n₁ n₂) _ _ _ _ (Nat.le_max_right _ _) h₂
  | _, _, _, .call hts hfd har hb => by
      obtain ⟨n₁, h₁⟩ := evalFuelList_complete hts
      obtain ⟨n₂, h₂⟩ := evalFuel_complete hb
      refine ⟨max n₁ n₂ + 1, ?_⟩
      simp only [evalFuel]
      simp only [evalFuelList_mono_of n₁ (max n₁ n₂) _
            (fun _ _ _ hh => evalFuel_mono n₁ (max n₁ n₂) _ _ _ _ (Nat.le_max_left _ _) hh) _ _ _ h₁,
          hfd, if_pos har]
      exact evalFuel_mono n₂ (max n₁ n₂) _ _ _ _ (Nat.le_max_right _ _) h₂

theorem evalFuelList_complete {P : Program} : ∀ {ρ : Env} {ts : List Term} {vs : List Val},
    EvalList P ρ ts vs → ∃ n, evalFuelList n P ρ ts = .inl vs
  | _, _, _, .nil => ⟨0, by simp [evalFuelList]⟩
  | _, _, _, .cons ht hts => by
      obtain ⟨n₁, h₁⟩ := evalFuel_complete ht
      obtain ⟨n₂, h₂⟩ := evalFuelList_complete hts
      refine ⟨max n₁ n₂, ?_⟩
      simp only [evalFuelList]
      simp only [evalFuel_mono n₁ (max n₁ n₂) _ _ _ _ (Nat.le_max_left _ _) h₁,
          evalFuelList_mono_of n₂ (max n₁ n₂) _
            (fun _ _ _ hh => evalFuel_mono n₂ (max n₁ n₂) _ _ _ _ (Nat.le_max_right _ _) hh) _ _ _ h₂]

end

end Projection
