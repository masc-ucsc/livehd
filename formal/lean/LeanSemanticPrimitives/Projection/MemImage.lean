/-
# A SELF-CONTAINED finite memory image, and its OBJECT-LANGUAGE evaluation

## The gap this closes

`Projection/MemLog.lean` gave a base INDEX plus an override list, and its
`denote` still took an external `Array (Int → BV)` of base functions.  Those are
valid relative write-log lemmas, but the base images were a HOST-FUNCTION ORACLE:
`encMemLog` encoded the index and the overrides, never the functions, so nothing
first-order could evaluate the result.  A projected `Program` cannot call a Lean
function sitting outside the encoding.  That obligation was NOT discharged there,
and this file does not reuse the index.

Here a memory image is finite first-order data and nothing else:

    MemImg := words : List BV   -- the actual contents, index = address
              dflt  : BV        -- every address outside [0, words.length)

`get` is therefore total without an oracle, and `encMemImg` encodes ALL of it.

## The reachable-state contract, stated rather than assumed

The reference memory is `Int → BV`, total over the integers; a finite table is
not.  The contract is explicit and is checked, never wished:

  * READS are total on both sides.  `get` answers `dflt` outside the table, and
    `readEn_eq` holds for every address with no hypothesis.
  * WRITES agree only where the table HAS the address.  `denote_setAt` carries
    `InRange` as a hypothesis, and `setAt` outside the range is a no-op rather
    than a silent extension.  A design is admissible only when its addresses are
    in range -- for a read/write memory the table is sized `2 ^ aw`, so every
    `aw`-bit address is in range by construction; `setAt_outOfRange` records what
    happens when it is not.
  * `SourceDesc.memConst` uses **`contents.size`**, NOT `2 ^ aw`: a ROM narrower
    than its address space reads `dflt = 0` above its contents, which is what
    `cert_mem_read` does against an image that was never written there.  Initial
    contents are PRESERVED, not zeroed.

No total first-order round trip for arbitrary `Int → BV` is claimed, because none
exists.  What is claimed is a round trip for `MemImg`, and an exact denotation.

## The object language really evaluates it

`memProg` is a `Program` in the projection's own object language, built from its
own `Prim`s -- list walking with `isNil`/`hd`/`tl`/`consP`, address arithmetic
with `eqI`/`ltI`/`addI`/`subI`/`mulI`/`divI`, and bit work with `bvMk`/`bvBit`.
It is NOT a host wrapper that calls `cert_mem_read`.  `getGo_body` proves the
table WALK correct for every list and address; `memGet_sound` lifts that to the
ENCODED-IMAGE wrapper, so `call 1` on an `encMemImg` equals `MemImg.get`.  The
worked examples at PicoRV32's shape are `evalFuel` runs over encoded data.

Fuel bounds differ per theorem and are NOT interchangeable: `getGo_body` needs
`4 * length + 8`, the literal-argument `getGo_sound` needs `+ 9`, and the wrapper
`memGet_sound` needs `+ 14`.

## Fuel, honestly

The lookup walks the table, so the old syntax-height bound does not cover it.

CORRECTION to an earlier note here: the bound is the TABLE LENGTH, not "the
address, fixed by the design".  The address is RUN-TIME data and is fixed by
nothing.  The walk does not need it to be: `getGo` stops at `nil`, so a negative
or huge address terminates there and yields the default.  What is
design-determined is the LENGTH (`2 ^ aw`, or `contents.size` for a ROM), and
that is what makes the bound design-dependent rather than data-dependent.
`memFuel` RECORDS a proposed bound; it is not yet a proved one -- see the
obligations at the end.  Wiring any bound into `Hw.checkResidual` is separately
open and is not assumed here.
-/
import LeanSemanticPrimitives.Projection.RuntimeEncoding
import LeanSemanticPrimitives.Projection.MemTree
import LeanSemanticPrimitives.Projection.AxiomGate

namespace Projection
open Compiler

/-! ## The image -/

structure MemImg where
  /-- the contents; index is the address -/
  words : List BV
  /-- the word at every address outside `[0, words.length)` -/
  dflt  : BV
  /-- how the image is ENCODED (`encMemImg`), not what it means: a cons chain of its words
  (`false`, every image but the fp engine's under `fpmem:tree`), or a balanced tree of them
  (`true`, `ObjectLanguageSemantics`' `memTreeTag`). `denote`, `get` and every operation on the
  words ignore it; the writes keep it. -/
  tree  : Bool := false
deriving Repr, Inhabited, DecidableEq

namespace MemImg

/-- Total, and with no external array: this is the whole image. -/
def get (m : MemImg) (x : Int) : BV :=
  if 0 ≤ x then m.words[x.toNat]?.getD m.dflt else m.dflt

/-- The image AS the reference's function-valued memory. -/
def denote (m : MemImg) : Int → BV := m.get

/-- `x` is an address the table actually holds. -/
def InRange (m : MemImg) (x : Int) : Prop := 0 ≤ x ∧ x.toNat < m.words.length

instance (m : MemImg) (x : Int) : Decidable (InRange m x) := by
  unfold InRange; infer_instance

/-- In range: replace.  Out of range: NO-OP, never a silent extension. -/
def setAt (m : MemImg) (x : Int) (d : BV) : MemImg :=
  if 0 ≤ x ∧ x.toNat < m.words.length then { m with words := m.words.set x.toNat d } else m

/-- A read/write memory covering an `aw`-bit address space. -/
def zeroImg (aw dw : Nat) : MemImg := ⟨List.replicate (2 ^ aw) (mk_bv dw 0), mk_bv dw 0, false⟩

/-- A memory's POWER-ON image (DCERT3 `MemoryDesc.init`): word `a` is `init[a]`,
or 0 past its end, as `lhd sim` fills a memory with 0 before it loads a file.
A full `2 ^ aw` table like `zeroImg`, which it is when `init` is empty. -/
def ofInit (aw dw : Nat) (init : Array Nat) : MemImg :=
  ⟨(List.range (2 ^ aw)).map (fun a => mk_bv dw (init.getD a 0)), mk_bv dw 0, false⟩

/-- `SourceDesc.memConst`: **actual contents**, zero above them.  The table is
`contents.size` long, NOT `2 ^ aw`, and the words are preserved. -/
def ofMemConst (dw : Nat) (contents : Array Int) : MemImg :=
  ⟨contents.toList.map (mk_bv dw), mk_bv dw 0, false⟩

@[simp] theorem get_neg (m : MemImg) {x : Int} (h : x < 0) : m.get x = m.dflt := by
  simp [get, Int.not_le.mpr h]

@[simp] theorem denote_eq_get (m : MemImg) : denote m = m.get := rfl

/-! ## Correspondence with the reference operators -/

/-- The read is the reference read, for EVERY address, with no hypothesis. -/
def readEn (w : Nat) (m : MemImg) (a en : BV) : BV := cert_mem_read w (denote m) a en

theorem readEn_eq (w : Nat) (m : MemImg) (a en : BV) :
    readEn w m a en = cert_mem_read w (denote m) a en := rfl

/-- The enabled write, as a table update. -/
def writeEn (m : MemImg) (a d en : BV) : MemImg :=
  if bv_nonzero en then setAt m (bv_uint a) d else m

/-- The byte-enabled write.  The masked word is computed against the CURRENT
contents at that address, exactly as the reference does. -/
def writeBE (w : Nat) (m : MemImg) (a d bev : BV) (byte_w : Nat) : MemImg :=
  if bv_nonzero bev then
    setAt m (bv_uint a) (cert_masked_update w (get m (bv_uint a)) d bev byte_w)
  else m

theorem get_setAt_self (m : MemImg) {x : Int} (h : InRange m x) (d : BV) :
    get (setAt m x d) x = d := by
  obtain ⟨h0, hl⟩ := h
  simp [setAt, get, h0, hl, List.getElem?_set_self]

theorem get_setAt_other (m : MemImg) (x y : Int) (d : BV) (hxy : y ≠ x) :
    get (setAt m x d) y = get m y := by
  unfold setAt
  by_cases h : 0 ≤ x ∧ x.toNat < m.words.length
  · simp only [h, if_true]
    by_cases hy : 0 ≤ y
    · have : y.toNat ≠ x.toNat := by
        intro hc; exact hxy (by omega)
      simp [get, hy, List.getElem?_set_ne (Ne.symm this)]
    · simp [get, hy]
  · simp [h]

/-- **The enabled write is faithful, where the table holds the address.**  The
hypothesis is the contract, not a convenience: a finite table cannot represent a
write to an address it does not have. -/
theorem denote_writeEn (m : MemImg) (a d en : BV) (h : InRange m (bv_uint a)) :
    denote (writeEn m a d en) = cert_mem_write (denote m) a d en := by
  unfold writeEn cert_mem_write
  by_cases hen : bv_nonzero en
  · simp only [hen, if_true]
    funext x
    by_cases hx : x = bv_uint a
    · subst hx; simpa using get_setAt_self m h d
    · simpa [hx] using get_setAt_other m (bv_uint a) x d hx
  · simp [hen]

/-- **The byte-enabled write is faithful**, under the same contract. -/
theorem denote_writeBE (w : Nat) (m : MemImg) (a d bev : BV) (byte_w : Nat)
    (h : InRange m (bv_uint a)) :
    denote (writeBE w m a d bev byte_w)
      = cert_mem_write_be w (denote m) a d bev byte_w := by
  unfold writeBE cert_mem_write_be
  by_cases hb : bv_nonzero bev
  · simp only [hb, if_true]
    funext x
    by_cases hx : x = bv_uint a
    · subst hx; simpa using get_setAt_self m h _
    · simpa [hx] using get_setAt_other m (bv_uint a) x _ hx
  · simp [hb]

/-- Out of range OUR table update is a no-op.  The REFERENCE write is NOT: a
`cert_mem_write` at an address the table does not hold takes effect on the
function-valued memory, which is exactly why `InRange` is a real premise of
`denote_writeEn`/`denote_writeBE` and must be ESTABLISHED for a supported
source/state/operand path, never assumed from a label.  `zeroImg_inRange`
establishes it for a `2 ^ aw` read/write table; a ROM is read-only, so no write
premise arises there. -/
theorem setAt_outOfRange (m : MemImg) {x : Int} (h : ¬ InRange m x) (d : BV) :
    setAt m x d = m := by
  unfold setAt InRange at *; simp [h]

/-- Every `aw`-bit address is in range of a `zeroImg aw dw`, so a read/write
memory built this way satisfies the contract by construction. -/
theorem zeroImg_inRange (aw dw : Nat) (a : BV) (h : a.width = aw) :
    InRange (zeroImg aw dw) (bv_uint a) := by
  have hpos : (0:Int) < 2 ^ a.width := by
    have : 0 < 2 ^ a.width := Nat.two_pow_pos a.width
    exact_mod_cast this
  have hnn : 0 ≤ bv_uint a := by
    unfold bv_uint; exact Int.emod_nonneg _ (Int.ne_of_gt hpos)
  have hlt : bv_uint a < 2 ^ a.width := by
    unfold bv_uint; exact Int.emod_lt_of_pos _ hpos
  refine ⟨hnn, ?_⟩
  unfold zeroImg
  simp only [List.length_replicate]
  subst h
  have hcast : ((2 ^ a.width : Nat) : Int) = (2:Int) ^ a.width := by
    simp [Int.natCast_pow]
  have hc : ((bv_uint a).toNat : Int) < ((2 ^ a.width : Nat) : Int) := by
    rw [Int.toNat_of_nonneg hnn, hcast]; exact hlt
  exact_mod_cast hc

/-- A ROM narrower than its address space reads zero above its contents -- what
`cert_mem_read` gives against an image never written there. -/
theorem ofMemConst_above (dw : Nat) (contents : Array Int) {x : Int}
    (h : contents.size ≤ x.toNat) (h0 : 0 ≤ x) :
    get (ofMemConst dw contents) x = mk_bv dw 0 := by
  simp [get, ofMemConst, h0, List.getElem?_eq_none, h]

/-! ## Encoding -/

def tagMemImg : Nat := 124

/-- An image as a CHAIN: `ctor 124 [w0 :: w1 :: ... :: nil, dflt]`, the encoding of every image
with `tree := false`. -/
def encChain (m : MemImg) : Val :=
  .ctor tagMemImg [encListG ofBV m.words, ofBV m.dflt]

/-- An image's words as a TREE (`ObjectLanguageSemantics`, `MemTree`): word `k` is
`ofBV words[k]`, a leaf past the words is the default. -/
def treeOf (ws : List BV) (d : BV) : Val :=
  MemTree.bld (fun k => (ws[k]?).map ofBV) (ofBV d) (MemTree.height ws.length)

/-- An image as a TREE: `ctor 127 [tree, dflt, int n, int h]`, the encoding of an image with
`tree := true`. -/
def encTree (ws : List BV) (d : BV) : Val :=
  .ctor memTreeTag [treeOf ws d, ofBV d, .int ws.length, .int (MemTree.height ws.length)]

/-- `encTree` as compiled code runs it: the words in an array, the tree built from it, each word
visited once (`encTree_eq_fast`). -/
def encTreeFast (ws : List BV) (d : BV) : Val :=
  let a := (ws.map ofBV).toArray
  let h := MemTree.height a.size
  .ctor memTreeTag [MemTree.bldA a (ofBV d) 0 1 h, ofBV d, .int a.size, .int h]

@[csimp] theorem encTree_eq_fast : @encTree = @encTreeFast := by
  funext ws d
  unfold encTree encTreeFast treeOf
  simp only [List.size_toArray, List.length_map]
  rw [MemTree.bldA_eq]
  congr 3
  funext k
  simp [List.getElem?_map]

/-- The encoding of an image: a chain, or a tree when `m.tree`. -/
@[inline] def encMemImg (m : MemImg) : Val :=
  if m.tree then encTree m.words m.dflt else encChain m

theorem encMemImg_chain {m : MemImg} (h : m.tree = false) : encMemImg m = encChain m := by
  simp [encMemImg, h]

theorem encMemImg_tree {m : MemImg} (h : m.tree = true) : encMemImg m = encTree m.words m.dflt := by
  simp [encMemImg, h]

/-- An encoding with two fields is a chain's: a tree's has four. -/
theorem tree_false_of_two {m : MemImg} {t : Nat} {a b : Val} (h : encMemImg m = .ctor t [a, b]) :
    m.tree = false := by
  cases ht : m.tree
  · rfl
  · rw [encMemImg_tree ht] at h
    simp [encTree] at h

/-- A chain decodes to an image with `tree := false`. -/
def decChain (v : Val) : Option MemImg :=
  (field2 tagMemImg v).bind (fun p =>
    (decListG asBV p.1).bind (fun ws =>
      (asBV p.2).map (fun d => ⟨ws, d, false⟩)))

/-- Words `i .. i + c - 1` of a tree of height `h`, each a `BV`. -/
def treeWords (tr : Val) (h : Nat) : Nat → Nat → Option (List BV)
  | _, 0 => some []
  | i, c + 1 => (asBV (MemTree.get tr i h)).bind fun b => (treeWords tr h (i + 1) c).map (b :: ·)

/-- A tree decodes to an image with `tree := true`, when it is the tree `encTree` builds of its
words (checked by encoding them again), so the codec stays canonical. -/
def decTree (v : Val) : Option MemImg :=
  match v with
  | .ctor t [tr, dv, .int n, .int _] =>
    if t = memTreeTag then
      match treeWords tr (MemTree.height n.toNat) 0 n.toNat, asBV dv with
      | some ws, some d => if Val.beq (encTree ws d) v then some ⟨ws, d, true⟩ else none
      | _, _ => none
    else none
  | _ => none

def decMemImg (v : Val) : Option MemImg :=
  match decChain v with
  | some m => some m
  | none => decTree v

theorem decChain_encChain (m : MemImg) (h : m.tree = false) : decChain (encChain m) = some m := by
  cases m with
  | mk ws d t =>
    simp only at h
    subst h
    simp [decChain, encChain, field2,
          decListG_encListG (e := ofBV) (d := asBV) asBV_ofBV]

theorem decChain_encTree (ws : List BV) (d : BV) : decChain (encTree ws d) = none := by
  simp [decChain, encTree, field2]

/-- The walk to word `k` of an image's tree finds the word. -/
theorem get_treeOf (ws : List BV) (d : BV) {k : Nat} (hk : k < ws.length) :
    MemTree.get (treeOf ws d) k (MemTree.height ws.length) = ofBV ws[k] := by
  unfold treeOf
  rw [MemTree.get_bld (fun l r h => by simp [ofBV, mkBV] at h) _ _ _
      (fun j k hjk hj => by
        simp only [Option.map_eq_none_iff, List.getElem?_eq_none_iff] at hj ⊢; omega)
      (Nat.lt_of_lt_of_le hk (MemTree.height_ge _))]
  simp [List.getElem?_eq_getElem hk]

theorem treeWords_treeOf (ws : List BV) (d : BV) :
    ∀ (c i : Nat), i + c = ws.length →
      treeWords (treeOf ws d) (MemTree.height ws.length) i c = some (ws.drop i)
  | 0, i, h => by simp [treeWords]; omega
  | c + 1, i, h => by
    have hi : i < ws.length := by omega
    simp only [treeWords, get_treeOf ws d hi, asBV_ofBV, Option.bind_some,
      treeWords_treeOf ws d c (i + 1) (by omega), Option.map_some]
    rw [List.drop_eq_getElem_cons hi]

theorem decTree_encTree (ws : List BV) (d : BV) : decTree (encTree ws d) = some ⟨ws, d, true⟩ := by
  have hw := treeWords_treeOf ws d ws.length 0 (by omega)
  simp only [List.drop_zero] at hw
  unfold decTree
  simp only [encTree, ↓reduceIte, Int.toNat_natCast, hw, asBV_ofBV, Val.beq_refl]

@[simp] theorem decMemImg_encMemImg (m : MemImg) : decMemImg (encMemImg m) = some m := by
  unfold decMemImg
  cases ht : m.tree
  · rw [encMemImg_chain ht, decChain_encChain m ht]
  · rw [encMemImg_tree ht, decChain_encTree]
    simp only
    rw [decTree_encTree]
    cases m with
    | mk ws d t => simp only at ht; subst ht; rfl

def MemRel (v : Val) (m : MemImg) : Prop := decMemImg v = some m

theorem MemRel_encMemImg (m : MemImg) : MemRel (encMemImg m) m := decMemImg_encMemImg m

theorem MemRel_functional {v : Val} {m n : MemImg} (h₁ : MemRel v m) (h₂ : MemRel v n) :
    m = n :=
  Option.some.inj (h₁ ▸ h₂)

end MemImg

/-! ## The OBJECT-LANGUAGE implementation

Nothing below calls `cert_mem_read`, `MemImg.get` or any other host function.
These are `Term`s over the projection's own `Prim`s, evaluated by `evalFuel`
against an `encMemImg`-encoded image.  That is the point: a projected `Program`
can run them, and no base-image oracle is reachable from one.

Function table:

    0  getGo  (ws, i, d)                         walk the table
    1  get    (img, x)                           unpack, bounds-check, walk
    2  setGo  (ws, i, d)                         rebuild with one word replaced
    3  set    (img, x, d)                        unpack, rebuild the ctor
    4  maskGo (i, w, old, new, bev, bw, pow)     the byte-mask, bit by bit
    5  writeBE(img, a, d, bev, w, bw)            mask then set
-/

namespace MemImg

/-- `getGo ws i d` -- first element when `i` reaches 0, `d` when the list runs out. -/
def fGetGo : FunDef := ⟨3,
  .ite (.prim .isNil [.var 0])
       (.var 2)
       (.ite (.prim .eqI [.var 1, .lit (.int 0)])
             (.prim .hd [.var 0])
             (.call 0 [.prim .tl [.var 0], .prim .subI [.var 1, .lit (.int 1)], .var 2]))⟩

/-- `get img x`.  Env on entry: `[img, x]`. -/
def fGet : FunDef := ⟨2,
  .letIn (.prim .ctorFieldsP [.var 0])            -- [fields, img, x]
    (.letIn (.prim .hd [.var 0])                  -- [ws, fields, img, x]
      (.letIn (.prim .hd [.prim .tl [.var 1]])    -- [d, ws, fields, img, x]
        (.ite (.prim .ltI [.var 4, .lit (.int 0)])
              (.var 0)
              (.call 0 [.var 1, .var 4, .var 0]))))⟩

/-- `setGo ws i d` -- out of range leaves the list unchanged, matching `setAt`. -/
def fSetGo : FunDef := ⟨3,
  .ite (.prim .isNil [.var 0])
       (.lit .nil)
       (.ite (.prim .eqI [.var 1, .lit (.int 0)])
             (.prim .consP [.var 2, .prim .tl [.var 0]])
             (.prim .consP [.prim .hd [.var 0],
                            .call 2 [.prim .tl [.var 0],
                                     .prim .subI [.var 1, .lit (.int 1)], .var 2]]))⟩

/-- `set img x d`.  Env on entry: `[img, x, d]`. -/
def fSet : FunDef := ⟨3,
  .letIn (.prim .ctorFieldsP [.var 0])            -- [fields, img, x, d]
    (.letIn (.prim .hd [.var 0])                  -- [ws, fields, img, x, d]
      (.letIn (.prim .hd [.prim .tl [.var 1]])    -- [df, ws, fields, img, x, d]
        (.ite (.prim .ltI [.var 4, .lit (.int 0)])
              (.var 3)
              (.prim .mkCtorP
                [.lit (.int 124),
                 .prim .consP [.call 2 [.var 1, .var 4, .var 5],
                               .prim .consP [.var 0, .lit .nil]]]))))⟩

/-- `maskGo i w old new bev bw pow` -- bit `i` comes from `new` when byte
`i / bw` is enabled, else from `old`; `pow` carries `2 ^ i`. -/
def fMaskGo : FunDef := ⟨7,
  .ite (.prim .leI [.var 1, .var 0])
       (.lit (.int 0))
       (.prim .addI
         [.ite (.ite (.prim .bvBit [.var 4, .prim .divI [.var 0, .var 5]])
                     (.prim .bvBit [.var 3, .var 0])
                     (.prim .bvBit [.var 2, .var 0]))
               (.var 6) (.lit (.int 0)),
          .call 4 [.prim .addI [.var 0, .lit (.int 1)], .var 1, .var 2, .var 3,
                   .var 4, .var 5, .prim .mulI [.var 6, .lit (.int 2)]]])⟩

/-- `writeBE img a d bev w bw`.  Env on entry: `[img, a, d, bev, w, bw]`. -/
def fWriteBE : FunDef := ⟨6,
  .ite (.prim .eqI [.prim .bvUint [.var 3], .lit (.int 0)])
       (.var 0)
       (.letIn (.prim .bvUint [.var 1])                                   -- [adr, img,a,d,bev,w,bw]
         (.letIn (.call 1 [.var 1, .var 0])                               -- [old, adr, img,a,d,bev,w,bw]
           (.letIn (.prim .bvMk
                     [.var 6,
                      .call 4 [.lit (.int 0), .var 6, .var 0, .var 4, .var 5,
                               .var 7, .lit (.int 1)]])                   -- [msk, old, adr, img,a,d,bev,w,bw]
             (.call 3 [.var 3, .var 2, .var 0]))))⟩

def memProg : Program := ⟨[fGetGo, fGet, fSetGo, fSet, fMaskGo, fWriteBE], 1⟩

/-! ### Executed, and what is NOT yet proved

The object-language functions below are RUN -- `#guard` evaluates them and fails
the build if the answer is wrong -- on PicoRV32's actual memory shape, `aw 5,
dw 32`.  Every run goes through `evalFuel` over `encMemImg`-encoded data, so it
is projected execution, not a host wrapper.

**The general lookup theorem is now PROVED** -- `getGo_body` and `getGo_sound`
above, for every list, every run-time address (negative, in range, or past the
end) and every fuel at or above `4 * length + 8`.  The earlier obstacle was
tactic plumbing, and the fix was to stop unfolding the six-function program with
a broad `simp`: the small one-step lemmas (`eval_lit_succ`, `eval_var_succ`,
`evalList_cons_eq`, `eval_prim_succ`, `eval_ite_*_succ`, `eval_call_succ`) do the
reduction explicitly, the list-index step is a separate lemma with its integer
arithmetic discharged by `omega`, and the induction is on the LIST.

What is still NOT proved for the other two paths: the `set`/`setGo` update and
the `maskGo`/`writeBE` byte mask have no general correspondence theorem yet, only
the executed `#guard`s below.  They are the next ones, and the same lemma kit
applies to them.

**Fuel is bounded statically, and NOT by the syntax height.**  `getGo` walks the
table and stops at `nil`, so its cost is the table LENGTH -- the run-time address
does not enter the bound, and is fixed by nothing.  `maskGo` runs once per bit,
so its cost is the word width.  Length and width are design-determined (`2 ^ aw`
or `contents.size`, and `dw`), which is what makes the bound design-dependent
rather than data-dependent.  `memFuel` RECORDS a proposal; `getGo_body` below
PROVES the lookup half of it.  The existing `Hw.checkResidual` height bound does
NOT cover these traversals, and wiring a bound into the checker is a separate
open obligation; nothing here assumes the old bound suffices. -/

/-- PROPOSED fuel bound -- in the table LENGTH (the walk stops at `nil`, so the
run-time address does not enter it) and the word width (one mask pass per bit).
This is a recorded proposal, NOT a theorem: nothing below proves it. -/
def memFuel (len width : Nat) : Nat := 4 * len + 6 * width + 32

/-! ### Small evaluation lemmas

Unfolding the whole six-function program with a broad `simp` does not drive the
nested `evalFuel`/`evalFuelList` matches to completion.  These one-step lemmas do
the reduction explicitly, so each proof below is a chain of rewrites rather than
a hope about `simp`. -/

section EvalHelpers
variable {P : Program} {ρ : Env}

theorem eval_lit_succ (n : Nat) (v : Val) : evalFuel (n + 1) P ρ (.lit v) = .value v := by
  simp [evalFuel]

@[simp] theorem evalList_nil_eq (n : Nat) : evalFuelList n P ρ ([] : List Term) = .inl [] := by
  cases n <;> simp [evalFuelList]

theorem eval_var_succ (n i : Nat) {v : Val} (h : ρ[i]? = some v) :
    evalFuel (n + 1) P ρ (.var i) = .value v := by
  simp [evalFuel, h]

theorem evalList_cons_eq (n : Nat) (t : Term) (ts : List Term) {v : Val} {vs : List Val}
    (h : evalFuel n P ρ t = .value v) (hs : evalFuelList n P ρ ts = .inl vs) :
    evalFuelList n P ρ (t :: ts) = .inl (v :: vs) := by
  simp [evalFuelList, h, hs]

theorem eval_prim_succ (n : Nat) (p : Prim) (ts : List Term) {vs : List Val} {r : Val}
    (hs : evalFuelList n P ρ ts = .inl vs) (hp : evalPrim p vs = .ok r) :
    evalFuel (n + 1) P ρ (.prim p ts) = .value r := by
  simp [evalFuel, hs, hp]

theorem eval_ite_true_succ (n : Nat) {c : Term} (a b : Term)
    (hc : evalFuel n P ρ c = .value (.bool true)) :
    evalFuel (n + 1) P ρ (.ite c a b) = evalFuel n P ρ a := by
  simp [evalFuel, hc]

theorem eval_ite_false_succ (n : Nat) {c : Term} (a b : Term)
    (hc : evalFuel n P ρ c = .value (.bool false)) :
    evalFuel (n + 1) P ρ (.ite c a b) = evalFuel n P ρ b := by
  simp [evalFuel, hc]

theorem eval_letIn_succ (n : Nat) {e : Term} (b : Term) {v : Val}
    (he : evalFuel n P ρ e = .value v) :
    evalFuel (n + 1) P ρ (.letIn e b) = evalFuel n P (v :: ρ) b := by
  simp [evalFuel, he]

theorem eval_call_succ (n f : Nat) (ts : List Term) {vs : List Val} {fd : FunDef}
    (hs : evalFuelList n P ρ ts = .inl vs) (hf : P.fn f = some fd)
    (ha : fd.arity = vs.length) :
    evalFuel (n + 1) P ρ (.call f ts) = evalFuel n P vs fd.body := by
  simp [evalFuel, hs, hf, ha]

end EvalHelpers

/-! ### The list-index step, with the integer arithmetic discharged separately -/

theorem cons_index_step (a : BV) (t : List BV) (d : BV) {x : Int} (hx : x ≠ 0) :
    (if 0 ≤ x then ((a :: t)[x.toNat]?.getD d) else d)
      = (if 0 ≤ x - 1 then (t[(x - 1).toNat]?.getD d) else d) := by
  by_cases hpos : 0 ≤ x
  · have h2 : (0:Int) ≤ x - 1 := by omega
    have hnat : x.toNat = (x - 1).toNat + 1 := by omega
    rw [if_pos hpos, if_pos h2, hnat, List.getElem?_cons_succ]
  · have h2 : ¬ (0:Int) ≤ x - 1 := by omega
    rw [if_neg hpos, if_neg h2]

/-- **The object-language table walk is correct for every list and every
run-time address.**

The address is quantified, not assumed small or known: a negative address and an
address past the end both walk to `nil` and give the default, which is what the
`if 0 ≤ x` records.  The fuel bound is in the TABLE LENGTH, and the induction is
on the LIST, so nothing here depends on the address.

Stated about the function BODY with a value environment, because that is what the
recursive `call` re-enters: its arguments are computed terms, so a hypothesis
phrased about a `call` with literal arguments would not apply. -/
theorem getGo_body : ∀ (ws : List BV) (x : Int) (d : BV) (n : Nat),
    4 * ws.length + 8 ≤ n →
    evalFuel n memProg [encListG ofBV ws, Val.int x, ofBV d] fGetGo.body
      = .value (ofBV (if 0 ≤ x then (ws[x.toNat]?.getD d) else d)) := by
  intro ws
  induction ws with
  | nil =>
    intro x d n hn
    simp only [List.length_nil] at hn
    rcases n with _ | _ | _ | k
    · omega
    · omega
    · omega
    have hc : evalFuel (k + 2) memProg [encListG ofBV ([] : List BV), Val.int x, ofBV d]
                (.prim .isNil [.var 0]) = .value (.bool true) :=
      eval_prim_succ (k + 1) _ _
        (evalList_cons_eq _ _ _ (eval_var_succ k 0 rfl) (evalList_nil_eq _)) (by simp [evalPrim, encListG])
    show evalFuel (k + 3) memProg _ (Term.ite _ _ _) = _
    rw [eval_ite_true_succ (k + 2) _ _ hc, eval_var_succ (k + 1) 2 rfl]
    simp
  | cons a t ih =>
    intro x d n hn
    simp only [List.length_cons] at hn
    rcases n with _ | _ | _ | _ | _ | k
    · omega
    · omega
    · omega
    · omega
    · omega
    have hL : encListG ofBV (a :: t) = .cons (ofBV a) (encListG ofBV t) := rfl
    have hc1 : evalFuel (k + 4) memProg [encListG ofBV (a :: t), Val.int x, ofBV d]
                 (.prim .isNil [.var 0]) = .value (.bool false) :=
      eval_prim_succ (k + 3) _ _
        (evalList_cons_eq _ _ _ (eval_var_succ (k + 2) 0 rfl) (evalList_nil_eq _))
        (by rw [hL]; simp [evalPrim])
    show evalFuel (k + 5) memProg _ (Term.ite _ _ _) = _
    rw [eval_ite_false_succ (k + 4) _ _ hc1]
    by_cases hx0 : x = 0
    · subst hx0
      have hc2 : evalFuel (k + 3) memProg [encListG ofBV (a :: t), Val.int 0, ofBV d]
                   (.prim .eqI [.var 1, .lit (.int 0)]) = .value (.bool true) :=
        eval_prim_succ (k + 2) _ _
          (evalList_cons_eq (k + 2) _ _ (eval_var_succ (k + 1) 1 rfl)
            (evalList_cons_eq (k + 2) _ _ (eval_lit_succ (k + 1) _) (evalList_nil_eq (k + 2))))
          (by simp [evalPrim])
      rw [eval_ite_true_succ (k + 3) _ _ hc2]
      rw [eval_prim_succ (k + 2) .hd [.var 0] (r := ofBV a)
            (evalList_cons_eq _ _ _ (eval_var_succ (k + 1) 0 rfl) (evalList_nil_eq _))
            (by rw [hL]; simp [evalPrim])]
      simp
    · have hc2 : evalFuel (k + 3) memProg [encListG ofBV (a :: t), Val.int x, ofBV d]
                   (.prim .eqI [.var 1, .lit (.int 0)]) = .value (.bool false) :=
        eval_prim_succ (k + 2) _ _
          (evalList_cons_eq (k + 2) _ _ (eval_var_succ (k + 1) 1 rfl)
            (evalList_cons_eq (k + 2) _ _ (eval_lit_succ (k + 1) _) (evalList_nil_eq (k + 2))))
          (by simp [evalPrim, hx0])
      rw [eval_ite_false_succ (k + 3) _ _ hc2]
      have hargs : evalFuelList (k + 2) memProg [encListG ofBV (a :: t), Val.int x, ofBV d]
          [.prim .tl [.var 0], .prim .subI [.var 1, .lit (.int 1)], .var 2]
          = .inl [encListG ofBV t, Val.int (x - 1), ofBV d] :=
        evalList_cons_eq _ _ _
          (eval_prim_succ (k + 1) .tl [.var 0]
            (evalList_cons_eq _ _ _ (eval_var_succ k 0 rfl) (evalList_nil_eq _))
            (by rw [hL]; simp [evalPrim]))
          (evalList_cons_eq _ _ _
            (eval_prim_succ (k + 1) .subI [.var 1, .lit (.int 1)]
              (evalList_cons_eq (k + 1) _ _ (eval_var_succ k 1 rfl)
                (evalList_cons_eq (k + 1) _ _ (eval_lit_succ k _) (evalList_nil_eq (k + 1))))
              (by simp [evalPrim]))
            (evalList_cons_eq _ _ _ (eval_var_succ (k + 1) 2 rfl) (evalList_nil_eq _)))
      rw [eval_call_succ (k + 2) 0 _ hargs rfl rfl]
      rw [cons_index_step a t d hx0]
      exact ih (x - 1) d (k + 2) (by omega)

/-- The same thing at the call site, for any sufficient fuel. -/
theorem getGo_sound (ws : List BV) (x : Int) (d : BV) (ρ : Env) (n : Nat)
    (hn : 4 * ws.length + 9 ≤ n) :
    evalFuel n memProg ρ
      (.call 0 [.lit (encListG ofBV ws), .lit (.int x), .lit (ofBV d)])
      = .value (ofBV (if 0 ≤ x then (ws[x.toNat]?.getD d) else d)) := by
  rcases n with _ | m
  · omega
  · have hargs : evalFuelList m memProg ρ
        [.lit (encListG ofBV ws), .lit (.int x), .lit (ofBV d)]
        = .inl [encListG ofBV ws, Val.int x, ofBV d] := by
      rcases m with _ | j
      · omega
      · exact evalList_cons_eq (j + 1) _ _ (eval_lit_succ j _)
          (evalList_cons_eq (j + 1) _ _ (eval_lit_succ j _)
            (evalList_cons_eq (j + 1) _ _ (eval_lit_succ j _) (evalList_nil_eq (j + 1))))
    rw [eval_call_succ m 0 _ hargs rfl rfl]
    exact getGo_body ws x d m (by omega)

/-- **The ENCODED-IMAGE wrapper is correct.**  `call 1` on an `encChain` equals
`MemImg.get` for every image and every run-time address -- negative, in range, or
past the contents.  This is the theorem the module header claims; the table walk
alone does not discharge it, because the wrapper also unpacks the constructor,
finds the default word and does the sign test. -/
theorem memGet_sound (m : MemImg) (x : Int) (ρ : Env) (n : Nat)
    (hn : 4 * m.words.length + 15 ≤ n) :
    evalFuel n memProg ρ (.call 1 [.lit (encChain m), .lit (.int x)])
      = .value (ofBV (m.get x)) := by
  rcases n with _|_|_|_|_|_|_|_|j
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  have hargs : evalFuelList (j + 7) memProg ρ
      [.lit (encChain m), .lit (.int x)] = .inl [encChain m, Val.int x] :=
    evalList_cons_eq (j + 7) _ _ (eval_lit_succ (j + 6) _)
      (evalList_cons_eq (j + 7) _ _ (eval_lit_succ (j + 6) _) (evalList_nil_eq (j + 7)))
  rw [eval_call_succ (j + 7) 1 _ hargs rfl rfl]
  have hf : evalFuel (j + 6) memProg [encChain m, Val.int x] (.prim .ctorFieldsP [.var 0])
      = .value (.cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil)) :=
    eval_prim_succ (j + 5) _ _
      (evalList_cons_eq (j + 5) _ _ (eval_var_succ (j + 4) 0 rfl) (evalList_nil_eq (j + 5)))
      (by simp [evalPrim, encChain, listVal])
  show evalFuel (j + 7) memProg _ (Term.letIn _ _) = _
  rw [eval_letIn_succ (j + 6) _ hf]
  have hw : evalFuel (j + 5) memProg
      [.cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m, Val.int x]
      (.prim .hd [.var 0]) = .value (encListG ofBV m.words) :=
    eval_prim_succ (j + 4) _ _
      (evalList_cons_eq (j + 4) _ _ (eval_var_succ (j + 3) 0 rfl) (evalList_nil_eq (j + 4)))
      (by simp [evalPrim])
  rw [eval_letIn_succ (j + 5) _ hw]
  have hdf : evalFuel (j + 4) memProg
      [encListG ofBV m.words, .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil),
       encChain m, Val.int x]
      (.prim .hd [.prim .tl [.var 1]]) = .value (ofBV m.dflt) :=
    eval_prim_succ (j + 3) _ _
      (evalList_cons_eq (j + 3) _ _
        (eval_prim_succ (j + 2) .tl [.var 1] (r := .cons (ofBV m.dflt) .nil)
          (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 1 rfl) (evalList_nil_eq (j + 2)))
          (by simp [evalPrim]))
        (evalList_nil_eq (j + 3)))
      (by simp [evalPrim])
  rw [eval_letIn_succ (j + 4) _ hdf]
  by_cases hneg : x < 0
  · have hc : evalFuel (j + 3) memProg
        [ofBV m.dflt, encListG ofBV m.words,
         .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m, Val.int x]
        (.prim .ltI [.var 4, .lit (.int 0)]) = .value (.bool true) :=
      eval_prim_succ (j + 2) _ _
        (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 4 rfl)
          (evalList_cons_eq (j + 2) _ _ (eval_lit_succ (j + 1) _) (evalList_nil_eq (j + 2))))
        (by simp [evalPrim, hneg])
    rw [eval_ite_true_succ (j + 3) _ _ hc, eval_var_succ (j + 2) 0 rfl,
        MemImg.get_neg m hneg]
  · have hc : evalFuel (j + 3) memProg
        [ofBV m.dflt, encListG ofBV m.words,
         .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m, Val.int x]
        (.prim .ltI [.var 4, .lit (.int 0)]) = .value (.bool false) :=
      eval_prim_succ (j + 2) _ _
        (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 4 rfl)
          (evalList_cons_eq (j + 2) _ _ (eval_lit_succ (j + 1) _) (evalList_nil_eq (j + 2))))
        (by simp [evalPrim, hneg])
    rw [eval_ite_false_succ (j + 3) _ _ hc]
    have hcargs : evalFuelList (j + 2) memProg
        [ofBV m.dflt, encListG ofBV m.words,
         .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m, Val.int x]
        [.var 1, .var 4, .var 0]
        = .inl [encListG ofBV m.words, Val.int x, ofBV m.dflt] :=
      evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 1 rfl)
        (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 4 rfl)
          (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 0 rfl) (evalList_nil_eq (j + 2))))
    rw [eval_call_succ (j + 2) 0 _ hcargs rfl rfl]
    have hpos : (0:Int) ≤ x := by omega
    rw [getGo_body m.words x m.dflt (j + 2) (by omega)]
    simp [MemImg.get, hpos]

/-! ### The update path -/

/-- The `set` analogue of `cons_index_step`.  Out of range -- negative, or past
the end -- the walk rebuilds the list unchanged, which is also what `List.set`
does past the end; the `if 0 ≤ x` is what keeps a negative address from being
read as index 0. -/
theorem cons_set_step (a : BV) (t : List BV) (v : BV) {x : Int} (hx : x ≠ 0) :
    (if 0 ≤ x then ((a :: t).set x.toNat v) else (a :: t))
      = a :: (if 0 ≤ x - 1 then (t.set (x - 1).toNat v) else t) := by
  by_cases hpos : 0 ≤ x
  · have h2 : (0:Int) ≤ x - 1 := by omega
    have hnat : x.toNat = (x - 1).toNat + 1 := by omega
    rw [if_pos hpos, if_pos h2, hnat, List.set_cons_succ]
  · have h2 : ¬ (0:Int) ≤ x - 1 := by omega
    rw [if_neg hpos, if_neg h2]

/-- **The object-language table UPDATE is correct for every list and every
run-time address.**  Same shape and same method as `getGo_body`; the bound is
looser (`5 * length + 14`) because the rebuild nests one level deeper. -/
theorem setGo_body : ∀ (ws : List BV) (x : Int) (v : BV) (n : Nat),
    5 * ws.length + 14 ≤ n →
    evalFuel n memProg [encListG ofBV ws, Val.int x, ofBV v] fSetGo.body
      = .value (encListG ofBV (if 0 ≤ x then (ws.set x.toNat v) else ws)) := by
  intro ws
  induction ws with
  | nil =>
    intro x v n hn
    simp only [List.length_nil] at hn
    rcases n with _ | _ | _ | k
    · omega
    · omega
    · omega
    have hc : evalFuel (k + 2) memProg [encListG ofBV ([] : List BV), Val.int x, ofBV v]
                (.prim .isNil [.var 0]) = .value (.bool true) :=
      eval_prim_succ (k + 1) _ _
        (evalList_cons_eq _ _ _ (eval_var_succ k 0 rfl) (evalList_nil_eq _))
        (by simp [evalPrim, encListG])
    show evalFuel (k + 3) memProg _ (Term.ite _ _ _) = _
    rw [eval_ite_true_succ (k + 2) _ _ hc, eval_lit_succ (k + 1) _]
    simp [encListG]
  | cons a t ih =>
    intro x v n hn
    simp only [List.length_cons] at hn
    rcases n with _ | _ | _ | _ | _ | _ | _ | k
    · omega
    · omega
    · omega
    · omega
    · omega
    · omega
    · omega
    have hL : encListG ofBV (a :: t) = .cons (ofBV a) (encListG ofBV t) := rfl
    have hc1 : evalFuel (k + 6) memProg [encListG ofBV (a :: t), Val.int x, ofBV v]
                 (.prim .isNil [.var 0]) = .value (.bool false) :=
      eval_prim_succ (k + 5) _ _
        (evalList_cons_eq _ _ _ (eval_var_succ (k + 4) 0 rfl) (evalList_nil_eq _))
        (by rw [hL]; simp [evalPrim])
    show evalFuel (k + 7) memProg _ (Term.ite _ _ _) = _
    rw [eval_ite_false_succ (k + 6) _ _ hc1]
    by_cases hx0 : x = 0
    · subst hx0
      have hc2 : evalFuel (k + 5) memProg [encListG ofBV (a :: t), Val.int 0, ofBV v]
                   (.prim .eqI [.var 1, .lit (.int 0)]) = .value (.bool true) :=
        eval_prim_succ (k + 4) _ _
          (evalList_cons_eq (k + 4) _ _ (eval_var_succ (k + 3) 1 rfl)
            (evalList_cons_eq (k + 4) _ _ (eval_lit_succ (k + 3) _) (evalList_nil_eq (k + 4))))
          (by simp [evalPrim])
      rw [eval_ite_true_succ (k + 5) _ _ hc2]
      rw [eval_prim_succ (k + 4) .consP [.var 2, .prim .tl [.var 0]]
            (r := .cons (ofBV v) (encListG ofBV t))
            (evalList_cons_eq (k + 4) _ _ (eval_var_succ (k + 3) 2 rfl)
              (evalList_cons_eq (k + 4) _ _
                (eval_prim_succ (k + 3) .tl [.var 0] (r := encListG ofBV t)
                  (evalList_cons_eq _ _ _ (eval_var_succ (k + 2) 0 rfl) (evalList_nil_eq _))
                  (by rw [hL]; simp [evalPrim]))
                (evalList_nil_eq (k + 4))))
            (by simp [evalPrim])]
      simp [encListG]
    · have hc2 : evalFuel (k + 5) memProg [encListG ofBV (a :: t), Val.int x, ofBV v]
                   (.prim .eqI [.var 1, .lit (.int 0)]) = .value (.bool false) :=
        eval_prim_succ (k + 4) _ _
          (evalList_cons_eq (k + 4) _ _ (eval_var_succ (k + 3) 1 rfl)
            (evalList_cons_eq (k + 4) _ _ (eval_lit_succ (k + 3) _) (evalList_nil_eq (k + 4))))
          (by simp [evalPrim, hx0])
      rw [eval_ite_false_succ (k + 5) _ _ hc2]
      have hargs : evalFuelList (k + 3) memProg [encListG ofBV (a :: t), Val.int x, ofBV v]
          [.prim .tl [.var 0], .prim .subI [.var 1, .lit (.int 1)], .var 2]
          = .inl [encListG ofBV t, Val.int (x - 1), ofBV v] :=
        evalList_cons_eq _ _ _
          (eval_prim_succ (k + 2) .tl [.var 0] (r := encListG ofBV t)
            (evalList_cons_eq _ _ _ (eval_var_succ (k + 1) 0 rfl) (evalList_nil_eq _))
            (by rw [hL]; simp [evalPrim]))
          (evalList_cons_eq _ _ _
            (eval_prim_succ (k + 2) .subI [.var 1, .lit (.int 1)]
              (evalList_cons_eq (k + 2) _ _ (eval_var_succ (k + 1) 1 rfl)
                (evalList_cons_eq (k + 2) _ _ (eval_lit_succ (k + 1) _) (evalList_nil_eq (k + 2))))
              (by simp [evalPrim]))
            (evalList_cons_eq _ _ _ (eval_var_succ (k + 2) 2 rfl) (evalList_nil_eq _)))
      rw [cons_set_step a t v hx0]
      rw [eval_prim_succ (k + 4) .consP
            [.prim .hd [.var 0],
             .call 2 [.prim .tl [.var 0], .prim .subI [.var 1, .lit (.int 1)], .var 2]]
            (r := .cons (ofBV a)
                    (encListG ofBV (if 0 ≤ x - 1 then (t.set (x - 1).toNat v) else t)))
            (evalList_cons_eq (k + 4) _ _
              (eval_prim_succ (k + 3) .hd [.var 0] (r := ofBV a)
                (evalList_cons_eq _ _ _ (eval_var_succ (k + 2) 0 rfl) (evalList_nil_eq _))
                (by rw [hL]; simp [evalPrim]))
              (evalList_cons_eq (k + 4) _ _
                (by rw [eval_call_succ (k + 3) 2 _ hargs rfl rfl]
                    exact ih (x - 1) v (k + 3) (by omega))
                (evalList_nil_eq (k + 4))))
            (by simp [evalPrim])]
      simp [encListG]

/-- **The ENCODED-IMAGE update wrapper is correct.**  `call 3` on an `encChain`
equals `encChain` of `setAt`, for every image, every run-time address and every
value.  A negative address returns the image untouched; an address past the
contents rebuilds it unchanged, which is `setAt`'s out-of-range no-op. -/
theorem memSet_sound (m : MemImg) (x : Int) (v : BV) (ρ : Env) (n : Nat)
    (hn : 5 * m.words.length + 24 ≤ n) :
    evalFuel n memProg ρ
      (.call 3 [.lit (encChain m), .lit (.int x), .lit (ofBV v)])
      = .value (encChain (setAt m x v)) := by
  rcases n with _|_|_|_|_|_|_|_|_|_|j
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  · omega
  have hargs : evalFuelList (j + 9) memProg ρ
      [.lit (encChain m), .lit (.int x), .lit (ofBV v)]
      = .inl [encChain m, Val.int x, ofBV v] :=
    evalList_cons_eq (j + 9) _ _ (eval_lit_succ (j + 8) _)
      (evalList_cons_eq (j + 9) _ _ (eval_lit_succ (j + 8) _)
        (evalList_cons_eq (j + 9) _ _ (eval_lit_succ (j + 8) _) (evalList_nil_eq (j + 9))))
  rw [eval_call_succ (j + 9) 3 _ hargs rfl rfl]
  have hf : evalFuel (j + 8) memProg [encChain m, Val.int x, ofBV v]
      (.prim .ctorFieldsP [.var 0])
      = .value (.cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil)) :=
    eval_prim_succ (j + 7) _ _
      (evalList_cons_eq (j + 7) _ _ (eval_var_succ (j + 6) 0 rfl) (evalList_nil_eq (j + 7)))
      (by simp [evalPrim, encChain, listVal])
  show evalFuel (j + 9) memProg _ (Term.letIn _ _) = _
  rw [eval_letIn_succ (j + 8) _ hf]
  have hw : evalFuel (j + 7) memProg
      [.cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m, Val.int x, ofBV v]
      (.prim .hd [.var 0]) = .value (encListG ofBV m.words) :=
    eval_prim_succ (j + 6) _ _
      (evalList_cons_eq (j + 6) _ _ (eval_var_succ (j + 5) 0 rfl) (evalList_nil_eq (j + 6)))
      (by simp [evalPrim])
  rw [eval_letIn_succ (j + 7) _ hw]
  have hdf : evalFuel (j + 6) memProg
      [encListG ofBV m.words, .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil),
       encChain m, Val.int x, ofBV v]
      (.prim .hd [.prim .tl [.var 1]]) = .value (ofBV m.dflt) :=
    eval_prim_succ (j + 5) _ _
      (evalList_cons_eq (j + 5) _ _
        (eval_prim_succ (j + 4) .tl [.var 1] (r := .cons (ofBV m.dflt) .nil)
          (evalList_cons_eq (j + 4) _ _ (eval_var_succ (j + 3) 1 rfl) (evalList_nil_eq (j + 4)))
          (by simp [evalPrim]))
        (evalList_nil_eq (j + 5)))
      (by simp [evalPrim])
  rw [eval_letIn_succ (j + 6) _ hdf]
  by_cases hneg : x < 0
  · have hc : evalFuel (j + 5) memProg
        [ofBV m.dflt, encListG ofBV m.words,
         .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m,
         Val.int x, ofBV v]
        (.prim .ltI [.var 4, .lit (.int 0)]) = .value (.bool true) :=
      eval_prim_succ (j + 4) _ _
        (evalList_cons_eq (j + 4) _ _ (eval_var_succ (j + 3) 4 rfl)
          (evalList_cons_eq (j + 4) _ _ (eval_lit_succ (j + 3) _) (evalList_nil_eq (j + 4))))
        (by simp [evalPrim, hneg])
    rw [eval_ite_true_succ (j + 5) _ _ hc, eval_var_succ (j + 4) 3 rfl]
    have : setAt m x v = m := setAt_outOfRange m (by unfold InRange; omega) v
    rw [this]
  · have hc : evalFuel (j + 5) memProg
        [ofBV m.dflt, encListG ofBV m.words,
         .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m,
         Val.int x, ofBV v]
        (.prim .ltI [.var 4, .lit (.int 0)]) = .value (.bool false) :=
      eval_prim_succ (j + 4) _ _
        (evalList_cons_eq (j + 4) _ _ (eval_var_succ (j + 3) 4 rfl)
          (evalList_cons_eq (j + 4) _ _ (eval_lit_succ (j + 3) _) (evalList_nil_eq (j + 4))))
        (by simp [evalPrim, hneg])
    rw [eval_ite_false_succ (j + 5) _ _ hc]
    have hpos : (0:Int) ≤ x := by omega
    have hcargs : evalFuelList (j + 2) memProg
        [ofBV m.dflt, encListG ofBV m.words,
         .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m,
         Val.int x, ofBV v]
        [.var 1, .var 4, .var 5]
        = .inl [encListG ofBV m.words, Val.int x, ofBV v] :=
      evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 1 rfl)
        (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 4 rfl)
          (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 5 rfl) (evalList_nil_eq (j + 2))))
    have hinner : evalFuel (j + 3) memProg
        [ofBV m.dflt, encListG ofBV m.words,
         .cons (encListG ofBV m.words) (.cons (ofBV m.dflt) .nil), encChain m,
         Val.int x, ofBV v]
        (.call 2 [.var 1, .var 4, .var 5])
        = .value (encListG ofBV (m.words.set x.toNat v)) := by
      rw [eval_call_succ (j + 2) 2 _ hcargs rfl rfl]
      rw [setGo_body m.words x v (j + 2) (by omega)]
      rw [if_pos hpos]
    rw [eval_prim_succ (j + 4) .mkCtorP
          [.lit (.int 124),
           .prim .consP [.call 2 [.var 1, .var 4, .var 5], .prim .consP [.var 0, .lit .nil]]]
          (r := encChain (setAt m x v))
          (evalList_cons_eq (j + 4) _ _ (eval_lit_succ (j + 3) _)
            (evalList_cons_eq (j + 4) _ _
              (eval_prim_succ (j + 3) .consP
                [.call 2 [.var 1, .var 4, .var 5], .prim .consP [.var 0, .lit .nil]]
                (r := .cons (encListG ofBV (m.words.set x.toNat v))
                        (.cons (ofBV m.dflt) .nil))
                (evalList_cons_eq (j + 3) _ _ hinner
                  (evalList_cons_eq (j + 3) _ _
                    (eval_prim_succ (j + 2) .consP [.var 0, .lit .nil]
                      (r := .cons (ofBV m.dflt) .nil)
                      (evalList_cons_eq (j + 2) _ _ (eval_var_succ (j + 1) 0 rfl)
                        (evalList_cons_eq (j + 2) _ _ (eval_lit_succ (j + 1) _)
                          (evalList_nil_eq (j + 2))))
                      (by simp [evalPrim]))
                    (evalList_nil_eq (j + 3))))
                (by simp [evalPrim]))
              (evalList_nil_eq (j + 4))))
          (by
            by_cases hin : x.toNat < m.words.length
            · simp [evalPrim, encChain, setAt, tagMemImg, hpos, hin, valList]
            · rw [List.set_eq_of_length_le (by omega)]
              simp [evalPrim, encChain, setAt, tagMemImg, hpos, hin, valList])]

/-! ### An unsupported operand shape, and an ACTUAL admission check

A 32-word `aw = 5` image given a deliberately WIDER 8-bit address 255: the
reference `cert_mem_write_be` writes at 255 and reads `0xDEADBEEF` back, while the
finite table has no such address, so the unguarded update leaves it unchanged and
the read gives the default 0.  They DIFFER.

**Scope, corrected.**  An earlier note here called that "a correctly refused
operand shape".  It was not refused by anything: the example merely falsifies the
`InRange` premise, so the guarded theorems never applied, and the executed helper
silently left the table alone.  A premise being false is not a producer
rejecting an input.  `writeChecked` below is a decidable, PROVED HOST HELPER: it returns `none` on
this shape, and its `some` case carries the reference correspondence.

**Scope, again, because the first correction did not go far enough.**  A helper
answering `none` is still not a PRODUCER refusing an input.  `writeChecked` is
not yet wired into the FP route, so nothing in the generator, the support report
or the checker consults it; calling this shape "actually refused" would make the
same mistake one level up.  It will be an admission path when `I_hw` calls it --
that integration is listed in the obligations at the end and has NOT happened. -/

/-- The operand-shape condition an enabled write must satisfy: the address the
table is indexed by has to be one the table HOLDS. -/
def writeAdmissible (m : MemImg) (a : BV) : Bool :=
  decide (0 ≤ bv_uint a) && decide ((bv_uint a).toNat < m.words.length)

theorem writeAdmissible_iff (m : MemImg) (a : BV) :
    writeAdmissible m a = true ↔ InRange m (bv_uint a) := by
  unfold writeAdmissible InRange
  simp

/-- The CHECKED byte-enabled write: a disabled write is a no-op and always
admitted; an enabled write is admitted only when the address is in range, and is
**refused** otherwise rather than silently dropped. -/
def writeChecked (w : Nat) (m : MemImg) (a d bev : BV) (byte_w : Nat) : Option MemImg :=
  if bv_nonzero bev then
    (if writeAdmissible m a then some (writeBE w m a d bev byte_w) else none)
  else some m

/-- **Every admitted write agrees with the reference.**  This is the theorem that
makes `writeChecked` an admission check rather than a filter: nothing it accepts
can disagree with `cert_mem_write_be`. -/
theorem writeChecked_sound (w : Nat) (m m' : MemImg) (a d bev : BV) (byte_w : Nat)
    (h : writeChecked w m a d bev byte_w = some m') :
    denote m' = cert_mem_write_be w (denote m) a d bev byte_w := by
  unfold writeChecked at h
  by_cases hb : bv_nonzero bev
  · rw [if_pos hb] at h
    by_cases ha : writeAdmissible m a
    · rw [if_pos ha] at h
      cases h
      exact denote_writeBE w m a d bev byte_w ((writeAdmissible_iff m a).mp ha)
    · rw [if_neg ha] at h; exact absurd h (by simp)
  · rw [if_neg hb] at h
    cases h
    unfold cert_mem_write_be
    rw [if_neg hb]



private def wideAddr : BV := mk_bv 8 255
private def imgW    : MemImg := zeroImg 5 32
private def datW    : BV := mk_bv 32 0xDEADBEEF

#guard cert_mem_read 32
         (cert_mem_write_be 32 (denote imgW) wideAddr datW (mk_bv 4 0xF) 8)
         wideAddr (mk_bv 1 1) == datW

#guard readEn 32 (writeBE 32 imgW wideAddr datW (mk_bv 4 0xF) 8) wideAddr (mk_bv 1 1)
       == mk_bv 32 0

/-- The helper answers `none` on this shape.  That is a sound HOST-SIDE decision
procedure, not a producer refusal: nothing in the FP route calls it yet. -/
example : writeChecked 32 imgW wideAddr datW (mk_bv 4 0xF) 8 = none := by decide

/-- …and it ADMITS the correctly shaped PicoRV32 write, so the check is not
merely conservative. -/
example : (writeChecked 32 imgW (mk_bv 5 7) datW (mk_bv 4 0xF) 8).isSome := by decide

/-- A disabled write is admitted and is a no-op, as the reference says. -/
example : writeChecked 32 imgW (mk_bv 5 7) datW (mk_bv 4 0) 8 = some imgW := by decide

/-- The two really do disagree on this shape -- kernel-checked, so the control
cannot rot into a no-op. -/
example :
    cert_mem_read 32 (cert_mem_write_be 32 (denote imgW) wideAddr datW (mk_bv 4 0xF) 8)
      wideAddr (mk_bv 1 1)
    ≠ readEn 32 (writeBE 32 imgW wideAddr datW (mk_bv 4 0xF) 8) wideAddr (mk_bv 1 1) := by
  decide

/-- …and the premise that excludes it is decidable and FALSE here, which is the
point: the guarded theorems never applied to this shape. -/
example : ¬ InRange imgW (bv_uint wideAddr) := by decide

/-! ## The memory PRIMITIVE, and its reference bridge

`Prim.memRead` evaluates an encoded image directly, with no call and no recursion
in the term, so an application of it is inside `fragB`'s fragment.  The walker it
uses lives in `ObjectLanguageSemantics` -- importing `MemImg` there would be a
cycle -- and operates on the ENCODED form: a cons chain of `BV`s plus a default
word, both inside the value.  Nothing in it indexes an external `Int → BV` table.

The three theorems below are the bridge: the tag the two sides agree on, the
walker against `MemImg.get`, and the primitive against `cert_mem_read`. -/

theorem tagMemImg_eq_memImgTag : tagMemImg = memImgTag := rfl

/-- The low-level walker computes exactly the image lookup, for every list and
every run-time address. -/
theorem valMemWalk_eq : ∀ (ws : List BV) (d : BV) (x : Int),
    valMemWalk (encListG ofBV ws) d x = (if 0 ≤ x then (ws[x.toNat]?.getD d) else d) := by
  intro ws
  induction ws with
  | nil => intro d x; simp [valMemWalk, encListG]
  | cons a t ih =>
    intro d x
    by_cases hx : x = 0
    · subst hx; simp [valMemWalk, encListG]
    · have : encListG ofBV (a :: t) = .cons (ofBV a) (encListG ofBV t) := rfl
      rw [this]
      simp only [valMemWalk, if_neg hx, ih]
      exact (cons_index_step a t d hx).symm

/-- An encoded word list passes the representation gate, so the gate costs valid
images nothing. -/
theorem valAllBV_encListG : ∀ (ws : List BV), valAllBV (encListG ofBV ws) = true := by
  intro ws
  induction ws with
  | nil => rfl
  | cons a t ih => simp [valAllBV, encListG, ih]

/-! ### The primitives on a chain image (`tree := false`) -/

theorem valMemRead_encChain (w : Nat) (m : MemImg) (a en : BV) :
    valMemRead w (encChain m) (ofBV a) (ofBV en)
      = some (cert_mem_read w (denote m) a en) := by
  unfold valMemRead encChain cert_mem_read
  simp only [asBV_ofBV, memImgTag, tagMemImg, valAllBV_encListG, Bool.and_true,
             if_true, Option.map_some]
  by_cases hen : bv_nonzero en
  · simp only [hen, if_true]
    rw [valMemWalk_eq m.words m.dflt (bv_uint a)]
    rfl
  · simp [hen]

/-! ### The WRITE primitive's reference bridge -/

theorem valLen_encListG : ∀ (ws : List BV), valLen (encListG ofBV ws) = ws.length := by
  intro ws; induction ws with
  | nil => rfl
  | cons a t ih => simp [valLen, encListG, ih]

theorem valInRange_iff (m : MemImg) (x : Int) :
    valInRange (encListG ofBV m.words) x = true ↔ InRange m x := by
  unfold valInRange InRange
  simp [valLen_encListG]

/-- The encoded update is the list update, for every address. -/
theorem valMemSet_encListG : ∀ (ws : List BV) (x : Int) (v : BV),
    valMemSet (encListG ofBV ws) x v
      = encListG ofBV (if 0 ≤ x then (ws.set x.toNat v) else ws) := by
  intro ws
  induction ws with
  | nil => intro x v; simp [valMemSet, encListG]
  | cons a t ih =>
    intro x v
    have hL : encListG ofBV (a :: t) = .cons (ofBV a) (encListG ofBV t) := rfl
    by_cases hx : x = 0
    · subst hx; simp [valMemSet, hL, encListG]
    · rw [hL]
      simp only [valMemSet, if_neg hx, ih]
      rw [cons_set_step a t v hx]
      rfl

theorem valMemWriteBE_encChain (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : bv_nonzero bev) (hr : InRange m (bv_uint a)) :
    valMemWriteBE w (encChain m) (ofBV a) (ofBV d) (ofBV bev) bw
      = some (encChain (writeBE w m a d bev bw)) := by
  have hrange : valInRange (encListG ofBV m.words) (bv_uint a) = true :=
    (valInRange_iff m (bv_uint a)).mpr hr
  have hwalk : valMemWalk (encListG ofBV m.words) m.dflt (bv_uint a) = get m (bv_uint a) := by
    rw [valMemWalk_eq m.words m.dflt (bv_uint a)]; rfl
  unfold valMemWriteBE encChain
  simp only [asBV_ofBV, memImgTag, tagMemImg, valAllBV_encListG, Bool.and_true, if_true,
             hen, hrange, hwalk]
  unfold writeBE setAt
  obtain ⟨h0, hl⟩ := hr
  rw [valMemSet_encListG m.words (bv_uint a) _, if_pos h0]
  simp [hen, h0, hl]

theorem valMemWrite_encChain (m : MemImg) (a d en : BV)
    (hen : bv_nonzero en) (hr : InRange m (bv_uint a)) :
    valMemWrite (encChain m) (ofBV a) (ofBV d) (ofBV en)
      = some (encChain (writeEn m a d en)) := by
  have hrange : valInRange (encListG ofBV m.words) (bv_uint a) = true :=
    (valInRange_iff m (bv_uint a)).mpr hr
  unfold valMemWrite encChain
  simp only [asBV_ofBV, memImgTag, tagMemImg, valAllBV_encListG, Bool.and_true, if_true,
             hen, hrange]
  unfold writeEn setAt
  obtain ⟨h0, hl⟩ := hr
  rw [valMemSet_encListG m.words (bv_uint a) _]
  simp [hen, h0, hl]

theorem valMemWrite_encChain_disabled (m : MemImg) (a d en : BV) (hen : ¬ bv_nonzero en) :
    valMemWrite (encChain m) (ofBV a) (ofBV d) (ofBV en) = some (encChain m) := by
  unfold valMemWrite encChain
  simp [asBV_ofBV, memImgTag, tagMemImg, valAllBV_encListG, hen]

theorem valMemWrite_encChain_outOfRange (m : MemImg) (a d en : BV)
    (hen : bv_nonzero en) (hr : ¬ InRange m (bv_uint a)) :
    valMemWrite (encChain m) (ofBV a) (ofBV d) (ofBV en) = none := by
  have hrange : valInRange (encListG ofBV m.words) (bv_uint a) = false := by
    have := (valInRange_iff m (bv_uint a))
    cases h : valInRange (encListG ofBV m.words) (bv_uint a)
    · rfl
    · exact absurd (this.mp h) hr
  unfold valMemWrite encChain
  simp [asBV_ofBV, memImgTag, tagMemImg, valAllBV_encListG, hen, hrange]

theorem valMemWriteBE_encChain_disabled (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : ¬ bv_nonzero bev) :
    valMemWriteBE w (encChain m) (ofBV a) (ofBV d) (ofBV bev) bw = some (encChain m) := by
  unfold valMemWriteBE encChain
  simp [asBV_ofBV, memImgTag, tagMemImg, valAllBV_encListG, hen]

theorem valMemWriteBE_encChain_outOfRange (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : bv_nonzero bev) (hr : ¬ InRange m (bv_uint a)) :
    valMemWriteBE w (encChain m) (ofBV a) (ofBV d) (ofBV bev) bw = none := by
  have hrange : valInRange (encListG ofBV m.words) (bv_uint a) = false := by
    have := (valInRange_iff m (bv_uint a))
    cases h : valInRange (encListG ofBV m.words) (bv_uint a)
    · rfl
    · exact absurd (this.mp h) hr
  unfold valMemWriteBE encChain
  simp [asBV_ofBV, memImgTag, tagMemImg, valAllBV_encListG, hen, hrange]

/-! ### The primitives on a tree image (`tree := true`)

The same answers as on the chain of the same image: `MemTree.get_bld` finds the word at the
address, `MemTree.set_bld` makes the updated tree the tree of the updated words, and the range
check reads the word count the tree carries. -/

theorem inRange_tree_iff (m : MemImg) (x : Int) :
    (0 ≤ x ∧ x < (m.words.length : Int)) ↔ InRange m x := by
  unfold InRange; omega

/-- Replacing word `x` of an image's tree is the tree of the updated words. -/
theorem set_treeOf (ws : List BV) (d v : BV) {x : Nat} (hx : x < ws.length) :
    MemTree.set (treeOf ws d) x (ofBV v) (MemTree.height ws.length)
      = treeOf (ws.set x v) d := by
  unfold treeOf
  rw [List.length_set,
    MemTree.set_bld _ _ x _
      (fun j k hjk hj => by
        simp only [Option.map_eq_none_iff, List.getElem?_eq_none_iff] at hj ⊢; omega)
      (Nat.lt_of_lt_of_le hx (MemTree.height_ge _))
      (by simp [List.getElem?_eq_getElem hx])]
  congr 1
  funext k
  unfold MemTree.upd
  by_cases hk : k = x
  · subst hk; simp [List.getElem?_set_self hx]
  · simp only [hk, ite_false]
    rw [List.getElem?_set_ne (Ne.symm hk)]

theorem valMemRead_encTree (w : Nat) (m : MemImg) (a en : BV) :
    valMemRead w (encTree m.words m.dflt) (ofBV a) (ofBV en)
      = some (cert_mem_read w (denote m) a en) := by
  unfold valMemRead encTree memTreeRead cert_mem_read
  simp only [asBV_ofBV, ↓reduceIte]
  by_cases hen : bv_nonzero en
  · simp only [hen, ↓reduceIte]
    by_cases hr : 0 ≤ bv_uint a ∧ bv_uint a < (m.words.length : Int)
    · have hk : (bv_uint a).toNat < m.words.length := by omega
      simp only [hr, and_self, ↓reduceIte, Int.toNat_natCast, get_treeOf m.words m.dflt hk,
        asBV_ofBV, Option.map_some, denote_eq_get, get, hr.1, List.getElem?_eq_getElem hk,
        Option.getD_some]
    · simp only [hr, ↓reduceIte, denote_eq_get, get]
      by_cases h0 : 0 ≤ bv_uint a
      · have hk : ¬ (bv_uint a).toNat < m.words.length := by omega
        simp [h0, List.getElem?_eq_none_iff.mpr (Nat.le_of_not_lt hk)]
      · simp [h0]
  · simp [hen]

theorem valMemWrite_encTree (m : MemImg) (a d en : BV)
    (hen : bv_nonzero en) (hr : InRange m (bv_uint a)) :
    valMemWrite (encTree m.words m.dflt) (ofBV a) (ofBV d) (ofBV en)
      = some (encTree (writeEn m a d en).words (writeEn m a d en).dflt) := by
  have hr' := (inRange_tree_iff m _).mpr hr
  have hk : (bv_uint a).toNat < m.words.length := by have := hr'.2; omega
  unfold valMemWrite encTree memTreeWrite
  simp only [asBV_ofBV, ↓reduceIte, hen, hr', and_self, Int.toNat_natCast,
    set_treeOf m.words m.dflt d hk]
  unfold writeEn setAt
  simp [hen, hr.1, hk, List.length_set]

theorem valMemWriteBE_encTree (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : bv_nonzero bev) (hr : InRange m (bv_uint a)) :
    valMemWriteBE w (encTree m.words m.dflt) (ofBV a) (ofBV d) (ofBV bev) bw
      = some (encTree (writeBE w m a d bev bw).words (writeBE w m a d bev bw).dflt) := by
  have hr' := (inRange_tree_iff m _).mpr hr
  have hk : (bv_uint a).toNat < m.words.length := by have := hr'.2; omega
  unfold valMemWriteBE encTree memTreeWriteBE
  simp only [asBV_ofBV, ↓reduceIte, hen, hr', and_self, Int.toNat_natCast,
    get_treeOf m.words m.dflt hk, Option.map_some, set_treeOf m.words m.dflt _ hk]
  unfold writeBE setAt
  simp [hen, hr.1, hk, List.length_set, get, List.getElem?_eq_getElem hk]

theorem valMemWrite_encTree_disabled (ws : List BV) (dv a d en : BV) (hen : ¬ bv_nonzero en) :
    valMemWrite (encTree ws dv) (ofBV a) (ofBV d) (ofBV en) = some (encTree ws dv) := by
  unfold valMemWrite memTreeWrite
  simp [encTree, hen]

theorem valMemWriteBE_encTree_disabled (w : Nat) (ws : List BV) (dv a d bev : BV) (bw : Nat)
    (hen : ¬ bv_nonzero bev) :
    valMemWriteBE w (encTree ws dv) (ofBV a) (ofBV d) (ofBV bev) bw = some (encTree ws dv) := by
  unfold valMemWriteBE memTreeWriteBE
  simp [encTree, hen]

theorem valMemWrite_encTree_outOfRange (m : MemImg) (a d en : BV)
    (hen : bv_nonzero en) (hr : ¬ InRange m (bv_uint a)) :
    valMemWrite (encTree m.words m.dflt) (ofBV a) (ofBV d) (ofBV en) = none := by
  have hr' : ¬ (0 ≤ bv_uint a ∧ bv_uint a < (m.words.length : Int)) :=
    fun h => hr ((inRange_tree_iff m _).mp h)
  unfold valMemWrite memTreeWrite
  simp only [encTree, asBV_ofBV, ↓reduceIte, hen, hr']

theorem valMemWriteBE_encTree_outOfRange (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : bv_nonzero bev) (hr : ¬ InRange m (bv_uint a)) :
    valMemWriteBE w (encTree m.words m.dflt) (ofBV a) (ofBV d) (ofBV bev) bw = none := by
  have hr' : ¬ (0 ≤ bv_uint a ∧ bv_uint a < (m.words.length : Int)) :=
    fun h => hr ((inRange_tree_iff m _).mp h)
  unfold valMemWriteBE memTreeWriteBE
  simp only [encTree, asBV_ofBV, ↓reduceIte, hen, hr']

/-! ### The bridge, on every image

Each statement is about `encMemImg m`, a chain or a tree as `m.tree` says, and holds for both. -/

theorem writeEn_tree (m : MemImg) (a d en : BV) : (writeEn m a d en).tree = m.tree := by
  unfold writeEn setAt; split <;> (try split) <;> rfl

theorem writeBE_tree (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat) :
    (writeBE w m a d bev bw).tree = m.tree := by
  unfold writeBE setAt; split <;> (try split) <;> rfl

/-- **The primitive is the reference read.**  For every image, address and
enable, on valid operands. -/
theorem valMemRead_eq (w : Nat) (m : MemImg) (a en : BV) :
    valMemRead w (encMemImg m) (ofBV a) (ofBV en)
      = some (cert_mem_read w (denote m) a en) := by
  cases ht : m.tree
  · rw [encMemImg_chain ht]; exact valMemRead_encChain w m a en
  · rw [encMemImg_tree ht]; exact valMemRead_encTree w m a en

/-- …and therefore so is the evaluator case. -/
theorem evalPrim_memRead (w : Nat) (m : MemImg) (a en : BV) :
    evalPrim .memRead [.int (Int.ofNat w), encMemImg m, ofBV a, ofBV en]
      = .ok (ofBV (cert_mem_read w (denote m) a en)) := by
  simp [evalPrim, widthOf, valMemRead_eq w m a en]

/-- **The write primitive is the reference byte-enabled write**, on an admitted
operand: enabled, in range, well-formed. -/
theorem valMemWriteBE_eq (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : bv_nonzero bev) (hr : InRange m (bv_uint a)) :
    valMemWriteBE w (encMemImg m) (ofBV a) (ofBV d) (ofBV bev) bw
      = some (encMemImg (writeBE w m a d bev bw)) := by
  cases ht : m.tree
  · rw [encMemImg_chain ht, encMemImg_chain (by rw [writeBE_tree]; exact ht)]
    exact valMemWriteBE_encChain w m a d bev bw hen hr
  · rw [encMemImg_tree ht, encMemImg_tree (by rw [writeBE_tree]; exact ht)]
    exact valMemWriteBE_encTree w m a d bev bw hen hr

/-! ### The PLAIN write, at the encoding

The same three statements as the byte-enabled write, for the primitive that
stores the datum RAW under a whole-operand `bv_nonzero` enable. -/

/-- **The plain write primitive is `MemImg.writeEn`**, on an admitted operand. -/
theorem valMemWrite_eq (m : MemImg) (a d en : BV)
    (hen : bv_nonzero en) (hr : InRange m (bv_uint a)) :
    valMemWrite (encMemImg m) (ofBV a) (ofBV d) (ofBV en)
      = some (encMemImg (writeEn m a d en)) := by
  cases ht : m.tree
  · rw [encMemImg_chain ht, encMemImg_chain (by rw [writeEn_tree]; exact ht)]
    exact valMemWrite_encChain m a d en hen hr
  · rw [encMemImg_tree ht, encMemImg_tree (by rw [writeEn_tree]; exact ht)]
    exact valMemWrite_encTree m a d en hen hr

/-- A DISABLED plain write is admitted and returns the EXACT prior image value
-- the same `Val`, not a reconstruction of it. -/
theorem valMemWrite_disabled (m : MemImg) (a d en : BV) (hen : ¬ bv_nonzero en) :
    valMemWrite (encMemImg m) (ofBV a) (ofBV d) (ofBV en) = some (encMemImg m) := by
  cases ht : m.tree
  · rw [encMemImg_chain ht]; exact valMemWrite_encChain_disabled m a d en hen
  · rw [encMemImg_tree ht]; exact valMemWrite_encTree_disabled m.words m.dflt a d en hen

/-- **An enabled plain write outside the table is REFUSED** by the primitive,
not dropped. -/
theorem valMemWrite_refuses_outOfRange (m : MemImg) (a d en : BV)
    (hen : bv_nonzero en) (hr : ¬ InRange m (bv_uint a)) :
    valMemWrite (encMemImg m) (ofBV a) (ofBV d) (ofBV en) = none := by
  cases ht : m.tree
  · rw [encMemImg_chain ht]; exact valMemWrite_encChain_outOfRange m a d en hen hr
  · rw [encMemImg_tree ht]; exact valMemWrite_encTree_outOfRange m a d en hen hr

/-- A DISABLED write is admitted and leaves the encoded image alone. -/
theorem valMemWriteBE_disabled (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : ¬ bv_nonzero bev) :
    valMemWriteBE w (encMemImg m) (ofBV a) (ofBV d) (ofBV bev) bw
      = some (encMemImg m) := by
  cases ht : m.tree
  · rw [encMemImg_chain ht]; exact valMemWriteBE_encChain_disabled w m a d bev bw hen
  · rw [encMemImg_tree ht]; exact valMemWriteBE_encTree_disabled w m.words m.dflt a d bev bw hen

/-- **An enabled write outside the table is REFUSED**, by the primitive itself --
not dropped, and not silently applied to a table that has no such address. -/
theorem valMemWriteBE_refuses_outOfRange (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : bv_nonzero bev) (hr : ¬ InRange m (bv_uint a)) :
    valMemWriteBE w (encMemImg m) (ofBV a) (ofBV d) (ofBV bev) bw = none := by
  cases ht : m.tree
  · rw [encMemImg_chain ht]; exact valMemWriteBE_encChain_outOfRange w m a d bev bw hen hr
  · rw [encMemImg_tree ht]; exact valMemWriteBE_encTree_outOfRange w m a d bev bw hen hr

/-- …and the evaluator case inherits all three. -/
theorem evalPrim_memWriteBE (w : Nat) (m : MemImg) (a d bev : BV) (bw : Nat)
    (hen : bv_nonzero bev) (hr : InRange m (bv_uint a)) :
    evalPrim .memWriteBE
      [.int (Int.ofNat w), encMemImg m, ofBV a, ofBV d, ofBV bev, .int (Int.ofNat bw)]
      = .ok (encMemImg (writeBE w m a d bev bw)) := by
  simp [evalPrim, widthOf, valMemWriteBE_eq w m a d bev bw hen hr]

/-! ### Where a tree is built: the whole-table check, and good trees

A chain is checked word by word on every access: the gate `valAllBV` refuses a chain with a
word that is not a `BV` (`valMemRead_refuses_badWords`). A tree is checked once, where it is
built: `ofChain?` builds the tree of a chain image only when every word of the chain is a `BV`
and so is the default, and refuses the chain otherwise (`ofChain?_refuses_badWords`). The fp
engine builds its trees so (`StateM.toTrees?`), from the chains of the state it loads.

A good tree is one `encMemImg` builds (`TreeGood`): every word a `BV`, the tree the codec
gives for them. What `ofChain?` builds is good (`ofChain?_good`), the writes keep a tree good
(`valMemWrite_good`, `valMemWriteBE_good`), and a read of a good tree with `BV` operands never
refuses (`valMemRead_good`). So a run never meets a tree with a bad word: the primitives check
only the word they read, and that check never fails. -/

/-- The words of a chain, in order, after `acc`. -/
def chainArr : Val → Array Val → Array Val
  | .cons a rest, acc => chainArr rest (acc.push a)
  | _, acc => acc

/-- **The tree of a chain image, built only after the whole-table check**: every word of the
chain a `BV` (`valAllBV`) and the default one too. A chain that fails it is refused (`none`). -/
def ofChain? (v : Val) : Option Val :=
  match v with
  | .ctor t [ws, dv] =>
    if t = memImgTag && valAllBV ws && (asBV dv).isSome then
      let a := chainArr ws #[]
      let h := MemTree.height a.size
      some (.ctor memTreeTag [MemTree.bldA a dv 0 1 h, dv, .int a.size, .int h])
    else none
  | _ => none

/-- A good tree image: the tree `encMemImg` builds for some image, so every word is a `BV`. -/
def TreeGood (v : Val) : Prop := ∃ m : MemImg, m.tree = true ∧ v = encMemImg m

theorem chainArr_encListG : ∀ (ws : List BV) (acc : Array Val),
    chainArr (encListG ofBV ws) acc = acc ++ (ws.map ofBV).toArray
  | [], acc => by simp [chainArr, encListG]
  | b :: ws, acc => by
    show chainArr (encListG ofBV ws) (acc.push (ofBV b)) = _
    rw [chainArr_encListG ws]
    simp

theorem eq_ofBV_of_asBV {v : Val} {b : BV} (h : asBV v = some b) : v = ofBV b :=
  canonical_BV h

/-- A chain that passes the gate is the encoding of its words. -/
theorem valAllBV_inv : ∀ {ws : Val}, valAllBV ws = true → ∃ l : List BV, ws = encListG ofBV l
  | .nil, _ => ⟨[], rfl⟩
  | .cons a rest, h => by
    simp only [valAllBV, Bool.and_eq_true, Option.isSome_iff_exists] at h
    obtain ⟨⟨b, hb⟩, hr⟩ := h
    obtain ⟨l, hl⟩ := valAllBV_inv hr
    exact ⟨b :: l, by rw [eq_ofBV_of_asBV hb, hl]; rfl⟩
  | .int _, h => by simp [valAllBV] at h
  | .bool _, h => by simp [valAllBV] at h
  | .ctor _ _, h => by simp [valAllBV] at h

/-- The tree `ofChain?` builds of a chain image is the tree encoding of the same image. -/
theorem ofChain?_encChain (m : MemImg) : ofChain? (encChain m) = some (encTree m.words m.dflt) := by
  unfold ofChain? encChain
  simp only [tagMemImg, memImgTag, ↓reduceIte, valAllBV_encListG, asBV_ofBV, Option.isSome_some,
    Bool.and_self, chainArr_encListG, Array.empty_append]
  rw [encTree_eq_fast]
  rfl

theorem ofChain?_encMemImg {m : MemImg} (h : m.tree = false) :
    ofChain? (encMemImg m) = some (encMemImg { m with tree := true }) := by
  rw [encMemImg_chain h, ofChain?_encChain, encMemImg_tree rfl]

/-- **The whole-table check, where a tree is built**: a chain with a word that is not a `BV`
is refused, as the chain's own gate refuses it (`valMemRead_refuses_badWords`). -/
theorem ofChain?_refuses_badWords (ws dv : Val) (h : valAllBV ws = false) :
    ofChain? (.ctor memImgTag [ws, dv]) = none := by
  simp [ofChain?, h]

/-- …and so is one whose default is not a `BV`. -/
theorem ofChain?_refuses_badDefault (ws dv : Val) (h : asBV dv = none) :
    ofChain? (.ctor memImgTag [ws, dv]) = none := by
  simp [ofChain?, h]

/-- **What `ofChain?` builds is good.** -/
theorem ofChain?_good {v t : Val} (h : ofChain? v = some t) : TreeGood t := by
  -- what `ofChain?` accepts is the chain of an image
  have key : ∃ l d, v = encChain ⟨l, d, false⟩ := by
    unfold ofChain? at h
    split at h
    · rename_i tg ws dv
      split at h
      · rename_i hc
        simp only [Bool.and_eq_true, decide_eq_true_eq, Option.isSome_iff_exists] at hc
        obtain ⟨⟨htg, hall⟩, ⟨d, hd⟩⟩ := hc
        obtain ⟨l, hl⟩ := valAllBV_inv hall
        exact ⟨l, d, by rw [htg, hl, eq_ofBV_of_asBV hd]; rfl⟩
      · cases h
    · cases h
  obtain ⟨l, d, rfl⟩ := key
  rw [ofChain?_encChain] at h
  cases h
  exact ⟨⟨l, d, true⟩, rfl, by rw [encMemImg_tree rfl]⟩

theorem encMemImg_good {m : MemImg} (h : m.tree = true) : TreeGood (encMemImg m) := ⟨m, h, rfl⟩

/-- **A read of a good tree never refuses**, given `BV` operands: no word of it is bad. -/
theorem valMemRead_good (w : Nat) {v a en : Val} (hv : TreeGood v) {a' en' : BV}
    (ha : asBV a = some a') (he : asBV en = some en') : (valMemRead w v a en).isSome := by
  obtain ⟨m, -, rfl⟩ := hv
  rw [eq_ofBV_of_asBV ha, eq_ofBV_of_asBV he, valMemRead_eq]
  rfl

/-- **A plain write keeps a tree good.** -/
theorem valMemWrite_good {v a d en v' : Val} (hv : TreeGood v)
    (h : valMemWrite v a d en = some v') : TreeGood v' := by
  obtain ⟨m, hm, rfl⟩ := hv
  cases ha : asBV a with
  | none =>
    rw [encMemImg_tree hm] at h
    simp [valMemWrite, encTree, ha] at h
  | some a' =>
  cases hd : asBV d with
  | none =>
    rw [encMemImg_tree hm] at h
    simp [valMemWrite, encTree, ha, hd] at h
  | some d' =>
  cases he : asBV en with
  | none =>
    rw [encMemImg_tree hm] at h
    simp [valMemWrite, encTree, ha, hd, he] at h
  | some en' =>
  rw [eq_ofBV_of_asBV ha, eq_ofBV_of_asBV hd, eq_ofBV_of_asBV he] at h
  by_cases hen : bv_nonzero en'
  · by_cases hr : InRange m (bv_uint a')
    · rw [valMemWrite_eq m a' d' en' hen hr] at h
      cases h
      exact encMemImg_good (by rw [writeEn_tree]; exact hm)
    · rw [valMemWrite_refuses_outOfRange m a' d' en' hen hr] at h; cases h
  · rw [valMemWrite_disabled m a' d' en' hen] at h
    cases h
    exact encMemImg_good hm

/-- **A byte-enabled write keeps a tree good.** -/
theorem valMemWriteBE_good (w : Nat) {v a d bev v' : Val} (bw : Nat) (hv : TreeGood v)
    (h : valMemWriteBE w v a d bev bw = some v') : TreeGood v' := by
  obtain ⟨m, hm, rfl⟩ := hv
  cases ha : asBV a with
  | none =>
    rw [encMemImg_tree hm] at h
    simp [valMemWriteBE, encTree, ha] at h
  | some a' =>
  cases hd : asBV d with
  | none =>
    rw [encMemImg_tree hm] at h
    simp [valMemWriteBE, encTree, ha, hd] at h
  | some d' =>
  cases he : asBV bev with
  | none =>
    rw [encMemImg_tree hm] at h
    simp [valMemWriteBE, encTree, ha, hd, he] at h
  | some b' =>
  rw [eq_ofBV_of_asBV ha, eq_ofBV_of_asBV hd, eq_ofBV_of_asBV he] at h
  by_cases hen : bv_nonzero b'
  · by_cases hr : InRange m (bv_uint a')
    · rw [valMemWriteBE_eq w m a' d' b' bw hen hr] at h
      cases h
      exact encMemImg_good (by rw [writeBE_tree]; exact hm)
    · rw [valMemWriteBE_refuses_outOfRange w m a' d' b' bw hen hr] at h; cases h
  · rw [valMemWriteBE_disabled w m a' d' b' bw hen] at h
    cases h
    exact encMemImg_good hm

/-! ### Arity, encoding and malformed-operand behaviour

Totality matters as much as the happy path: the evaluator must ANSWER on junk,
not get stuck. -/

/- the declared arity -/
#guard Prim.arity .memRead == 4
/- the code round trip, with no existing primitive renumbered -/
#guard decPrim (encPrim .memRead) == some .memRead
#guard primCode .memRead == 32
#guard primCode .bvShl == 31
/-- **The gate refuses a malformed word chain.**  A chain containing a non-`BV`
answers `none`, so nothing downstream sees a default silently substituted for a
word that was never a word. -/
theorem valMemRead_refuses_badWords (w : Nat) (ws dv a en : Val) (h : valAllBV ws = false) :
    valMemRead w (.ctor memImgTag [ws, dv]) a en = none := by
  unfold valMemRead
  cases ha : asBV a <;> cases he : asBV en <;> simp [h]

/- THE DEFECT THIS GATE FIXES, kept as a control.  Before the gate, this image
   gave `decMemImg = none` and `evalPrim .memRead = .ok (BV 32 7)` -- the default
   word standing in for a malformed one.  Now both refuse. -/
#guard decMemImg (.ctor 124 [.cons (.int 5) .nil, ofBV (mk_bv 32 7)]) == none
#guard (match evalPrim .memRead
          [.int 32, .ctor 124 [.cons (.int 5) .nil, ofBV (mk_bv 32 7)],
           ofBV (mk_bv 5 0), ofBV (mk_bv 1 1)] with
        | .error _ => true | _ => false)

/- a malformed image is an error, not a wrong answer -/
#guard (match evalPrim .memRead [.int 32, .nil, ofBV (mk_bv 5 1), ofBV (mk_bv 1 1)] with | .error _ => true | _ => false)
/- a wrong tag is an error -/
#guard (evalPrim .memRead
          [.int 32, .ctor 99 [.nil, ofBV (mk_bv 32 0)], ofBV (mk_bv 5 1), ofBV (mk_bv 1 1)]).isOk
       == false
/- the wrong operand count is an error -/
#guard (match evalPrim .memRead [.int 32, encMemImg (zeroImg 5 32)] with | .error _ => true | _ => false)
/- a non-BV address is an error -/
#guard (evalPrim .memRead
          [.int 32, encMemImg (zeroImg 5 32), .nil, ofBV (mk_bv 1 1)]).isOk == false

/- THE SAME CONTROLS ON A TREE (`tree := true`): the whole-table check moved to where a tree is
   built. A chain with a bad word is refused there; a good tree's word reads as the chain's; a
   bad word put into a tree by hand is refused only when it is read. -/
#guard MemImg.ofChain? (.ctor 124 [.cons (ofBV (mk_bv 32 1)) (.cons (.int 5) .nil), ofBV (mk_bv 32 7)]) == none
#guard (MemImg.ofChain? (encMemImg (zeroImg 3 32))) == some (encMemImg { zeroImg 3 32 with tree := true })
#guard (match evalPrim .memRead
          [.int 32, encMemImg { ofMemConst 32 #[11, 22, 33] with tree := true }, ofBV (mk_bv 5 1),
           ofBV (mk_bv 1 1)] with
        | .ok v => v == ofBV (mk_bv 32 22) | _ => false)
#guard (match evalPrim .memRead
          [.int 32, encMemImg { ofMemConst 32 #[11, 22, 33] with tree := true }, ofBV (mk_bv 5 9),
           ofBV (mk_bv 1 1)] with
        | .ok v => v == ofBV (mk_bv 32 0) | _ => false)
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg { zeroImg 5 32 with tree := true }, ofBV (mk_bv 8 255),
           ofBV (mk_bv 32 0xDEADBEEF), ofBV (mk_bv 4 0xF), .int 8] with
        | .error _ => true | _ => false)
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg { zeroImg 5 32 with tree := true }, ofBV (mk_bv 5 7),
           ofBV (mk_bv 32 0xFFFFFFFF), ofBV (mk_bv 4 1), .int 8] with
        | .ok img => img == encMemImg { (writeBE 32 (zeroImg 5 32) (mk_bv 5 7) (mk_bv 32 0xFFFFFFFF)
                                          (mk_bv 4 1) 8) with tree := true }
                     && decMemImg img == some { (writeBE 32 (zeroImg 5 32) (mk_bv 5 7)
                                          (mk_bv 32 0xFFFFFFFF) (mk_bv 4 1) 8) with tree := true }
        | _ => false)
/- a hand-made tree of 2 words whose word 1 is not a BV: reading word 0 succeeds (only the word
   read is checked), reading word 1 is refused; `decMemImg` refuses the tree, which no codec built -/
#guard (match evalPrim .memRead
          [.int 32, .ctor memTreeTag [.cons (ofBV (mk_bv 32 4)) (.int 5), ofBV (mk_bv 32 0), .int 2,
             .int 1], ofBV (mk_bv 1 0), ofBV (mk_bv 1 1)] with
        | .ok v => v == ofBV (mk_bv 32 4) | _ => false)
#guard (match evalPrim .memRead
          [.int 32, .ctor memTreeTag [.cons (ofBV (mk_bv 32 4)) (.int 5), ofBV (mk_bv 32 0), .int 2,
             .int 1], ofBV (mk_bv 1 1), ofBV (mk_bv 1 1)] with
        | .error _ => true | _ => false)
#guard decMemImg (.ctor memTreeTag [.cons (ofBV (mk_bv 32 4)) (.int 5), ofBV (mk_bv 32 0), .int 2, .int 1])
       == none

/-! ### Discriminating runs of the WRITE primitive -/

/- a full-width write, then a read of the SAME word, both through primitives -/
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg (zeroImg 5 32), ofBV (mk_bv 5 7), ofBV (mk_bv 32 0xDEADBEEF),
           ofBV (mk_bv 4 0xF), .int 8] with
        | .ok img => (match evalPrim .memRead
                        [.int 32, img, ofBV (mk_bv 5 7), ofBV (mk_bv 1 1)] with
                      | .ok v => v == ofBV (mk_bv 32 0xDEADBEEF) | _ => false)
        | _ => false)
/- a PARTIAL byte mask: byte 0 only, so 0x000000FF -/
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg (zeroImg 5 32), ofBV (mk_bv 5 7), ofBV (mk_bv 32 0xFFFFFFFF),
           ofBV (mk_bv 4 1), .int 8] with
        | .ok img => (match evalPrim .memRead
                        [.int 32, img, ofBV (mk_bv 5 7), ofBV (mk_bv 1 1)] with
                      | .ok v => v == ofBV (mk_bv 32 0x000000FF) | _ => false)
        | _ => false)
/- a NEIGHBOUR is untouched -/
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg (zeroImg 5 32), ofBV (mk_bv 5 7), ofBV (mk_bv 32 0xDEADBEEF),
           ofBV (mk_bv 4 0xF), .int 8] with
        | .ok img => (match evalPrim .memRead
                        [.int 32, img, ofBV (mk_bv 5 8), ofBV (mk_bv 1 1)] with
                      | .ok v => v == ofBV (mk_bv 32 0) | _ => false)
        | _ => false)
/- a DISABLED write leaves the encoded image identical -/
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg (zeroImg 5 32), ofBV (mk_bv 5 7), ofBV (mk_bv 32 0xDEADBEEF),
           ofBV (mk_bv 4 0), .int 8] with
        | .ok img => img == encMemImg (zeroImg 5 32) | _ => false)
/- an ENABLED OUT-OF-RANGE write is REFUSED BY THE PRIMITIVE -- the wide 8-bit
   address 255 against a 32-word table -/
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg (zeroImg 5 32), ofBV (mk_bv 8 255), ofBV (mk_bv 32 0xDEADBEEF),
           ofBV (mk_bv 4 0xF), .int 8] with
        | .error _ => true | _ => false)
/- a ROM's initial contents survive a write to a different word -/
#guard (match evalPrim .memWriteBE
          [.int 32, encMemImg (ofMemConst 32 #[11, 22, 33]), ofBV (mk_bv 5 0),
           ofBV (mk_bv 32 99), ofBV (mk_bv 4 0xF), .int 8] with
        | .ok img => (match evalPrim .memRead
                        [.int 32, img, ofBV (mk_bv 5 2), ofBV (mk_bv 1 1)] with
                      | .ok v => v == ofBV (mk_bv 32 33) | _ => false)
        | _ => false)
/- arity and code, with nothing renumbered -/
#guard Prim.arity .memWriteBE == 6
#guard primCode .memWriteBE == 33
#guard primCode .memRead == 32
#guard decPrim (encPrim .memWriteBE) == some .memWriteBE

/-! ### Discriminating runs of the PRIMITIVE on encoded data -/

/- a ROM read returns its INITIALISED word, through the primitive -/
#guard (match evalPrim .memRead
          [.int 32, encMemImg (ofMemConst 32 #[11, 22, 33]), ofBV (mk_bv 5 1), ofBV (mk_bv 1 1)] with
        | .ok v => v == ofBV (mk_bv 32 22)
        | _     => false)
/- above the contents it reads the default -/
#guard (match evalPrim .memRead
          [.int 32, encMemImg (ofMemConst 32 #[11, 22, 33]), ofBV (mk_bv 5 9), ofBV (mk_bv 1 1)] with
        | .ok v => v == ofBV (mk_bv 32 0)
        | _     => false)
/- a DISABLED read is zero, whatever the contents -/
#guard (match evalPrim .memRead
          [.int 32, encMemImg (ofMemConst 32 #[11, 22, 33]), ofBV (mk_bv 5 1), ofBV (mk_bv 1 0)] with
        | .ok v => v == ofBV (mk_bv 32 0)
        | _     => false)
/- a write through the checked host helper is visible to the PRIMITIVE -/
#guard (match writeChecked 32 (zeroImg 5 32) (mk_bv 5 7) (mk_bv 32 0xBEEF) (mk_bv 4 0xF) 8 with
        | some m' => (match evalPrim .memRead
                             [.int 32, encMemImg m', ofBV (mk_bv 5 7), ofBV (mk_bv 1 1)] with
                      | .ok v => v == ofBV (mk_bv 32 0xBEEF)
                      | _     => false)
        | none    => false)

/-! ### Worked runs at PicoRV32's shape (`aw 5, dw 32`) -/

/-- A 32-entry, 32-bit register file, all zero -- `cpuregs`'s shape. -/
def picoImg : MemImg := zeroImg 5 32

private def addr7 : BV := mk_bv 5 7
private def w32   : Val := .int 32
private def bw8   : Val := .int 8

/- Read address 7 of the zeroed file, IN THE OBJECT LANGUAGE. -/
#guard evalFuel 400 memProg []
         (.call 1 [.lit (encMemImg picoImg), .lit (.int 7)])
       == .value (ofBV (mk_bv 32 0))

/- Full-width masked write of `0xDEADBEEF` at address 7, then read it back --
both steps in the object language, the write feeding the read. -/
#guard (match evalFuel 4000 memProg []
          (.call 5 [.lit (encMemImg picoImg), .lit (ofBV addr7),
                    .lit (ofBV (mk_bv 32 0xDEADBEEF)), .lit (ofBV (mk_bv 4 0xF)),
                    .lit w32, .lit bw8]) with
        | .value img => evalFuel 400 memProg [] (.call 1 [.lit img, .lit (.int 7)])
        | r          => r)
       == .value (ofBV (mk_bv 32 0xDEADBEEF))

/- A PARTIAL byte mask: write `0xFFFFFFFF` with only byte 0 enabled over a zero
word.  The answer must be `0x000000FF`, not `0xFFFFFFFF` -- this is the case a
mask that ignored `bev` would get wrong. -/
#guard (match evalFuel 4000 memProg []
          (.call 5 [.lit (encMemImg picoImg), .lit (ofBV addr7),
                    .lit (ofBV (mk_bv 32 0xFFFFFFFF)), .lit (ofBV (mk_bv 4 1)),
                    .lit w32, .lit bw8]) with
        | .value img => evalFuel 400 memProg [] (.call 1 [.lit img, .lit (.int 7)])
        | r          => r)
       == .value (ofBV (mk_bv 32 0x000000FF))

/- A second partial mask at a different byte lane: byte 2 only, so `0x00FF0000`. -/
#guard (match evalFuel 4000 memProg []
          (.call 5 [.lit (encMemImg picoImg), .lit (ofBV addr7),
                    .lit (ofBV (mk_bv 32 0xFFFFFFFF)), .lit (ofBV (mk_bv 4 4)),
                    .lit w32, .lit bw8]) with
        | .value img => evalFuel 400 memProg [] (.call 1 [.lit img, .lit (.int 7)])
        | r          => r)
       == .value (ofBV (mk_bv 32 0x00FF0000))

/- A DISABLED write leaves the image untouched, byte for byte. -/
#guard evalFuel 4000 memProg []
         (.call 5 [.lit (encMemImg picoImg), .lit (ofBV addr7),
                   .lit (ofBV (mk_bv 32 0xDEADBEEF)), .lit (ofBV (mk_bv 4 0)),
                   .lit w32, .lit bw8])
       == .value (encMemImg picoImg)

/- A neighbouring address is undisturbed by the write. -/
#guard (match evalFuel 4000 memProg []
          (.call 5 [.lit (encMemImg picoImg), .lit (ofBV addr7),
                    .lit (ofBV (mk_bv 32 0xDEADBEEF)), .lit (ofBV (mk_bv 4 0xF)),
                    .lit w32, .lit bw8]) with
        | .value img => evalFuel 400 memProg [] (.call 1 [.lit img, .lit (.int 8)])
        | r          => r)
       == .value (ofBV (mk_bv 32 0))

/- **The two implementations agree on this data.**  The object-language write
produces exactly the encoding of what the HOST `writeBE` produces -- which is the
shape the eventual general theorem has to take. -/
#guard evalFuel 4000 memProg []
         (.call 5 [.lit (encMemImg picoImg), .lit (ofBV addr7),
                   .lit (ofBV (mk_bv 32 0xDEADBEEF)), .lit (ofBV (mk_bv 4 0xF)),
                   .lit w32, .lit bw8])
       == .value (encMemImg (writeBE 32 picoImg addr7 (mk_bv 32 0xDEADBEEF) (mk_bv 4 0xF) 8))

/- …and on the partial-mask case too, which is the one that discriminates. -/
#guard evalFuel 4000 memProg []
         (.call 5 [.lit (encMemImg picoImg), .lit (ofBV addr7),
                   .lit (ofBV (mk_bv 32 0xFFFFFFFF)), .lit (ofBV (mk_bv 4 1)),
                   .lit w32, .lit bw8])
       == .value (encMemImg (writeBE 32 picoImg addr7 (mk_bv 32 0xFFFFFFFF) (mk_bv 4 1) 8))

/- A ROM keeps its CONTENTS: `ofMemConst` is `contents.size` long, and reading
inside it returns the initialised word, not zero. -/
#guard evalFuel 400 memProg []
         (.call 1 [.lit (encMemImg (ofMemConst 32 #[11, 22, 33])), .lit (.int 1)])
       == .value (ofBV (mk_bv 32 22))

/- …and above the contents it reads the default, which is what `cert_mem_read`
gives against an image never written there. -/
#guard evalFuel 400 memProg []
         (.call 1 [.lit (encMemImg (ofMemConst 32 #[11, 22, 33])), .lit (.int 9)])
       == .value (ofBV (mk_bv 32 0))

end MemImg

/-! ## A memory-aware runtime state, as first-order data

`RuntimeState` holds `mems : Array (Int → BV)`, which no first-order encoding can
carry.  `StateM` is the representable counterpart: the same flops, and one
`MemImg` per memory.  `denote` maps it onto the reference `RuntimeState`, so the
two are related by a FUNCTION rather than by an assumption.

The existing memory-free path is UNTOUCHED.  `encState`/`decState` and `StateRel`
keep their meaning and their theorems; `denote_memFree` below says exactly how
this codec extends the old one, so the memory-free case is a special case rather
than something replaced. -/

structure StateM where
  flops : Array BV
  mems  : Array MemImg
deriving Repr, Inhabited, DecidableEq

namespace StateM

/-- The reference state this denotes: each finite image becomes the
function-valued memory it means. -/
def denote (s : StateM) : RuntimeState :=
  { flops := s.flops, mems := s.mems.map MemImg.denote }

@[simp] theorem denote_flops (s : StateM) : (denote s).flops = s.flops := rfl

@[simp] theorem denote_mems_size (s : StateM) : (denote s).mems.size = s.mems.size := by
  simp [denote]

/-- **Memory-free compatibility.**  A state with no images denotes a `MemFree`
reference state, and conversely -- which is what makes the existing memory-free
path a special case of this one rather than something it replaces. -/
theorem denote_memFree (s : StateM) : MemFree (denote s) ↔ s.mems = #[] := by
  constructor
  · intro h
    have hs : s.mems.size = 0 := by
      have := congrArg Array.size h
      simpa [denote] using this
    exact Array.eq_empty_of_size_eq_zero hs
  · intro h; simp [MemFree, denote, h]

theorem denote_of_memFree (s : StateM) (h : s.mems = #[]) :
    denote s = { flops := s.flops, mems := #[] } := by
  simp [denote, h]

def tagStateM : Nat := 125

@[inline] def encStateM (s : StateM) : Val :=
  .ctor tagStateM [encBVs s.flops, encArr MemImg.encMemImg s.mems]

def decStateM (v : Val) : Option StateM :=
  (field2 tagStateM v).bind (fun p =>
    (decBVs p.1).bind (fun fs =>
      (decArr MemImg.decMemImg p.2).map (fun ms => ⟨fs, ms⟩)))

/-- The round trip: flops AND every memory image survive. -/
@[simp] theorem decStateM_encStateM (s : StateM) : decStateM (encStateM s) = some s := by
  cases s with
  | mk fs ms =>
    simp [decStateM, encStateM, field2, decBVs_encBVs,
          decArr_encArr (e := MemImg.encMemImg) (d := MemImg.decMemImg)
            MemImg.decMemImg_encMemImg]

/-- `t` is an element of the cons chain `v`. -/
inductive ListMem (t : Val) : Val → Prop
  | head (rest : Val) : ListMem t (.cons t rest)
  | tail (a : Val) {rest : Val} : ListMem t rest → ListMem t (.cons a rest)

/-! ### The state with its memories as trees (the fp engine's `fpmem:tree`)

`withTrees` marks every memory image a tree; it denotes the same state (`denote_withTrees`).
`toTrees?` builds the same thing on an encoded state, with the whole-table check of every image
(`MemImg.ofChain?`): `toTrees?_encStateM` says it gives `encStateM s.withTrees` for a state of
chains, and a state with an image that fails the check is refused (`toTrees?_refuses`). -/

/-- Every memory image of the state as a tree. -/
def withTrees (s : StateM) : StateM :=
  { s with mems := s.mems.map fun m => { m with tree := true } }

@[simp] theorem denote_withTrees (s : StateM) : s.withTrees.denote = s.denote := by
  simp only [denote, withTrees, Array.map_map]
  rfl

/-- Each image of an encoded list of images as its tree (`MemImg.ofChain?`); `none` when one is
refused. -/
def memsToTrees : Val → Option Val
  | .cons m rest => (MemImg.ofChain? m).bind fun t => (memsToTrees rest).map (.cons t)
  | .nil => some .nil
  | _ => none

/-- An encoded state with every memory image as its tree, each built after the whole-table check;
`none` when an image fails it. -/
def toTrees? (v : Val) : Option Val :=
  match v with
  | .ctor t [fs, ms] =>
    if t = tagStateM then (memsToTrees ms).map fun ms' => .ctor tagStateM [fs, ms'] else none
  | _ => none

theorem memsToTrees_encListG : ∀ (l : List MemImg), (∀ m ∈ l, m.tree = false) →
    memsToTrees (encListG MemImg.encMemImg l)
      = some (encListG MemImg.encMemImg (l.map fun m => { m with tree := true }))
  | [], _ => rfl
  | m :: l, h => by
    show (MemImg.ofChain? (MemImg.encMemImg m)).bind
        (fun t => (memsToTrees (encListG MemImg.encMemImg l)).map (Val.cons t)) = _
    rw [MemImg.ofChain?_encMemImg (h m (List.mem_cons_self ..)),
      memsToTrees_encListG l (fun m' hm' => h m' (List.mem_cons_of_mem _ hm'))]
    rfl

/-- **The trees of a state of chains** are the encoding of the state with its images as trees. -/
theorem toTrees?_encStateM (s : StateM) (h : ∀ m ∈ s.mems, m.tree = false) :
    toTrees? (encStateM s) = some (encStateM s.withTrees) := by
  unfold toTrees? encStateM encArr
  simp only [↓reduceIte]
  rw [memsToTrees_encListG s.mems.toList (fun m hm => h m (Array.mem_toList_iff.mp hm))]
  simp [withTrees]

/-- **A state with an image that fails the whole-table check is refused.** -/
theorem toTrees?_refuses {fs m rest : Val} (h : MemImg.ofChain? m = none) :
    toTrees? (.ctor tagStateM [fs, .cons m rest]) = none := by
  simp [toTrees?, memsToTrees, h]

/-- What `toTrees?` builds holds only good trees, so a run on it never meets a bad word. -/
theorem memsToTrees_good : ∀ {ms ms' : Val}, memsToTrees ms = some ms' →
    ∀ t, ListMem t ms' → MemImg.TreeGood t
  | .cons m rest, ms', h, t, ht => by
    simp only [memsToTrees, Option.bind_eq_some_iff, Option.map_eq_some_iff] at h
    obtain ⟨t0, h0, r, hr, rfl⟩ := h
    cases ht with
    | head => exact MemImg.ofChain?_good h0
    | tail _ ht => exact memsToTrees_good hr t ht
  | .nil, ms', h, t, ht => by
    simp only [memsToTrees, Option.some.injEq] at h
    subst h; cases ht
  | .int _, _, h, _, _ => by simp [memsToTrees] at h
  | .bool _, _, h, _, _ => by simp [memsToTrees] at h
  | .ctor _ _, _, h, _, _ => by simp [memsToTrees] at h

/-- `StateRelM v s` -- object value `v` denotes memory-aware state `s`. -/
def StateRelM (v : Val) (s : StateM) : Prop := decStateM v = some s

theorem StateRelM_encStateM (s : StateM) : StateRelM (encStateM s) s := decStateM_encStateM s

/-- One value denotes at most one state -- the obligation `StateRel_functional`
carries on the memory-free side. -/
theorem StateRelM_functional {v : Val} {s t : StateM}
    (h₁ : StateRelM v s) (h₂ : StateRelM v t) : s = t :=
  Option.some.inj (h₁ ▸ h₂)

/-- …and it pins the REFERENCE state too, which is what a runtime relation built
on this will need. -/
theorem StateRelM_denote_functional {v : Val} {s t : StateM}
    (h₁ : StateRelM v s) (h₂ : StateRelM v t) : denote s = denote t :=
  congrArg denote (StateRelM_functional h₁ h₂)

/- The PROVED UPDATE-wrapper bound at PicoRV32's table size: 5*32+24 = 184 fuel.
Writing word 7 and reading it back, both through the object language. -/
#guard (match evalFuel 184 MemImg.memProg []
          (.call 3 [.lit (MemImg.encMemImg (MemImg.zeroImg 5 32)), .lit (.int 7),
                    .lit (ofBV (mk_bv 32 0xC0FFEE))]) with
        | .value img => evalFuel 143 MemImg.memProg [] (.call 1 [.lit img, .lit (.int 7)])
        | r          => r)
       == .value (ofBV (mk_bv 32 0xC0FFEE))

/- The PROVED WRAPPER bound at PicoRV32's table size: 4*32+15 = 143 fuel, on an
encoded image, inside the table and past it. -/
#guard evalFuel 143 MemImg.memProg []
         (.call 1 [.lit (MemImg.encMemImg (MemImg.zeroImg 5 32)), .lit (.int 31)])
       == .value (ofBV (mk_bv 32 0))
#guard evalFuel 143 MemImg.memProg []
         (.call 1 [.lit (MemImg.encMemImg (MemImg.ofMemConst 32 #[11, 22, 33])), .lit (.int 2)])
       == .value (ofBV (mk_bv 32 33))

/- The PROVED bound at PicoRV32's table size (32 words): 4*32+9 = 137 fuel is
enough for a get-call at an address inside the table, at the far end, and past
it.  These agree with `getGo_sound`; they are a sanity run of it, not its proof. -/
#guard evalFuel 137 MemImg.memProg [] (.call 0 [.lit (encListG ofBV (List.replicate 32 (mk_bv 32 0))),
         .lit (.int 31), .lit (ofBV (mk_bv 32 7))]) == .value (ofBV (mk_bv 32 0))
#guard evalFuel 137 MemImg.memProg [] (.call 0 [.lit (encListG ofBV (List.replicate 32 (mk_bv 32 0))),
         .lit (.int 100000), .lit (ofBV (mk_bv 32 7))]) == .value (ofBV (mk_bv 32 7))
#guard evalFuel 137 MemImg.memProg [] (.call 0 [.lit (encListG ofBV (List.replicate 32 (mk_bv 32 0))),
         .lit (.int (-100)), .lit (ofBV (mk_bv 32 7))]) == .value (ofBV (mk_bv 32 7))

/-! ### The memory-bearing RESULT codec, and its relation to the REAL RuntimeResult -/

def tagResultM : Nat := 126

/-- A result carrying a memory-bearing next state. -/
structure ResultM where
  nextState : StateM
  outputs   : Array BV
deriving Repr, Inhabited, DecidableEq

/-- The REFERENCE result this denotes -- `RuntimeResult`, not `StateM`. -/
def ResultM.denote (r : ResultM) : RuntimeResult :=
  { nextState := StateM.denote r.nextState, outputs := r.outputs }

@[inline] def encResultM (r : ResultM) : Val :=
  .ctor tagResultM [encStateM r.nextState, encBVs r.outputs]

def decResultM (v : Val) : Option ResultM :=
  (field2 tagResultM v).bind (fun p =>
    (decStateM p.1).bind (fun st =>
      (decBVs p.2).map (fun os => ⟨st, os⟩)))

@[simp] theorem decResultM_encResultM (r : ResultM) : decResultM (encResultM r) = some r := by
  cases r with
  | mk st os => simp [decResultM, encResultM, field2, decBVs_encBVs]

/-- `ResultRelM v r` -- object value `v` denotes memory-bearing result `r`. -/
def ResultRelM (v : Val) (r : ResultM) : Prop := decResultM v = some r

theorem ResultRelM_encResultM (r : ResultM) : ResultRelM (encResultM r) r := decResultM_encResultM r

theorem ResultRelM_functional {v : Val} {r q : ResultM}
    (h₁ : ResultRelM v r) (h₂ : ResultRelM v q) : r = q :=
  Option.some.inj (h₁ ▸ h₂)

/-- …and it pins the REFERENCE result, which is what an adequacy statement needs. -/
theorem ResultRelM_denote_functional {v : Val} {r q : ResultM}
    (h₁ : ResultRelM v r) (h₂ : ResultRelM v q) : ResultM.denote r = ResultM.denote q :=
  congrArg ResultM.denote (ResultRelM_functional h₁ h₂)

/-- **Memory-free compatibility at the result level**: a result with no memory
images denotes a `MemFree` reference next state, so the old path is a special
case here too. -/
theorem ResultM_denote_memFree (r : ResultM) :
    MemFree (ResultM.denote r).nextState ↔ r.nextState.mems = #[] :=
  StateM.denote_memFree r.nextState

/-! ### The RUNTIME denotation relation -- to the real `RuntimeState`/`RuntimeResult`

SCOPE CORRECTION.  `StateRelM v s` has `s : StateM` and says only
`decStateM v = some s`; `ResultRelM` is the same shape for `ResultM`.  Those pin
the decoded WITNESS, not the independent reference value, so neither is the
relation an adequacy statement needs.  The relations below are, and they are the
ones the bridge must use:

    StateRelR  v s  :=  ∃ sm, decStateM  v = some sm ∧ StateM.denote  sm = s
    ResultRelR v r  :=  ∃ rm, decResultM v = some rm ∧ ResultM.denote rm = r

A representable witness plus equality of its denotation.  No finite codec for an
arbitrary `Int → BV` state is claimed -- `Representable` below is exactly the
condition under which one exists, and it is a hypothesis, never an assumption. -/

/-- `v` denotes the reference state `s`. -/
def StateRelR (v : Val) (s : RuntimeState) : Prop :=
  ∃ sm : StateM, decStateM v = some sm ∧ StateM.denote sm = s

/-- `v` denotes the reference result `r`. -/
def ResultRelR (v : Val) (r : RuntimeResult) : Prop :=
  ∃ rm : ResultM, decResultM v = some rm ∧ ResultM.denote rm = r

/-- A reference state is REPRESENTABLE when some finite `StateM` denotes it.
This is the honest form of "the state has a finite representation": an arbitrary
`Int → BV` memory has none, and every theorem below carries this as a premise
rather than assuming it. -/
def Representable (s : RuntimeState) : Prop := ∃ sm : StateM, StateM.denote sm = s

/-- Round trip: an encoded representable state denotes exactly what it came from. -/
theorem StateRelR_encStateM (sm : StateM) : StateRelR (encStateM sm) (StateM.denote sm) :=
  ⟨sm, decStateM_encStateM sm, rfl⟩

theorem ResultRelR_encResultM (rm : ResultM) : ResultRelR (encResultM rm) (ResultM.denote rm) :=
  ⟨rm, decResultM_encResultM rm, rfl⟩

/-- **One value denotes at most one reference state.**  This is the property the
relation has to have to be usable in adequacy, and it follows from the codec's
functionality rather than being postulated. -/
theorem StateRelR_functional {v : Val} {s t : RuntimeState}
    (h₁ : StateRelR v s) (h₂ : StateRelR v t) : s = t := by
  obtain ⟨a, ha, rfl⟩ := h₁
  obtain ⟨b, hb, rfl⟩ := h₂
  exact congrArg StateM.denote (Option.some.inj (ha ▸ hb))

theorem ResultRelR_functional {v : Val} {r q : RuntimeResult}
    (h₁ : ResultRelR v r) (h₂ : ResultRelR v q) : r = q := by
  obtain ⟨a, ha, rfl⟩ := h₁
  obtain ⟨b, hb, rfl⟩ := h₂
  exact congrArg ResultM.denote (Option.some.inj (ha ▸ hb))

/- Canonicality of this relation -- that a related value IS its witness's
   encoding -- needs a `Canonical encMemImg decMemImg` lemma, which does not
   exist yet.  It is listed in the obligations rather than asserted here. -/

/-- **Memory-free compatibility of the runtime relation.**  A value that denotes
a `MemFree` reference state has no images in its witness, so the old memory-free
path is a special case of this relation rather than something beside it. -/
theorem StateRelR_memFree {v : Val} {s : RuntimeState} (h : StateRelR v s) :
    MemFree s ↔ ∃ sm, decStateM v = some sm ∧ sm.mems = #[] ∧ StateM.denote sm = s := by
  obtain ⟨sm, hdec, hden⟩ := h
  constructor
  · intro hmf
    exact ⟨sm, hdec, (StateM.denote_memFree sm).mp (hden ▸ hmf), hden⟩
  · rintro ⟨sm', hdec', hmf', hden'⟩
    have heq : sm' = sm := Option.some.inj (hdec' ▸ hdec)
    have hm : sm.mems = #[] := heq ▸ hmf'
    exact hden ▸ (StateM.denote_memFree sm).mpr hm

/- A memory-bearing state really does survive the codec, carrying a ROM's
initial contents: this is the case `decState` cannot represent at all. -/
#guard decStateM (encStateM ⟨#[mk_bv 3 5], #[MemImg.ofMemConst 32 #[11, 22, 33]]⟩)
       == some ⟨#[mk_bv 3 5], #[MemImg.ofMemConst 32 #[11, 22, 33]]⟩

end StateM

/-! ## The memory source/commit layer -- HOST functions, not yet `I_hw`

SCOPE, stated first because the namespace name invites a stronger reading:
everything in `Projection.Hardware` is a HOST Lean function.  `I_hw`'s encoded
source dispatch, its operator dispatch and its state/result shape are UNCHANGED
by this section.  What is built here is the layer `I_hw` will need -- matched to
the reference by theorems -- not the rewiring itself.  Every definition is matched to its reference counterpart by a
theorem, so nothing here is "like" the reference -- it denotes it.

Reference, for the record (`Compiler/Runtime.lean`, `Compiler/DesignSemantics.lean`):

    sourceValue .memImg idx _ _        = .mem (s.mems[idx]?.getD (fun _ => mk_bv 0 0))
    sourceValue .memConst _ dw cs      = .mem (fun x => if 0 ≤ x ∧ x.toNat < cs.size
                                                       then mk_bv dw cs[x.toNat]! else mk_bv dw 0)
    srcMemNext rho e s idx m           = if fires e m.clock then (rho m.nextImg).asMem
                                         else s.mems[idx]?.getD (fun _ => mk_bv 0 0)

The `memConst` bound is `contents.size`, NOT `2 ^ aw`, and the default is zero --
which is exactly how `ofMemConst` was already defined. -/

namespace Hardware

/-- The empty image: no words, zero-width zero default.  This is what the
reference reads for an absent memory. -/
def absentImg : MemImg := ⟨[], mk_bv 0 0, false⟩

@[simp] theorem absentImg_denote : MemImg.denote absentImg = (fun _ => mk_bv 0 0) := by
  funext x
  by_cases h : 0 ≤ x <;> simp [MemImg.denote, MemImg.get, absentImg, h]

/-- `memImg idx`: the state's image, or the absent image. -/
def srcMemImg (s : StateM) (idx : Nat) : MemImg := s.mems[idx]?.getD absentImg

/-- **The source denotes the reference source.** -/
theorem srcMemImg_denote (s : StateM) (idx : Nat) :
    MemImg.denote (srcMemImg s idx)
      = ((StateM.denote s).mems[idx]?.getD (fun _ => mk_bv 0 0)) := by
  unfold srcMemImg StateM.denote
  simp only [Array.getElem?_map]
  cases h : s.mems[idx]? with
  | none     => simpa [h] using absentImg_denote
  | some img => simp [h, MemImg.denote]

/-- **`memConst` denotes the reference ROM**, with `contents.size` as the bound
and zero as the default -- initial contents preserved, not re-derived. -/
theorem ofMemConst_denote (dw : Nat) (contents : Array Int) (x : Int) :
    MemImg.denote (MemImg.ofMemConst dw contents) x
      = (if 0 ≤ x ∧ x.toNat < contents.size
         then mk_bv dw (contents[x.toNat]!) else mk_bv dw 0) := by
  unfold MemImg.denote MemImg.get MemImg.ofMemConst
  by_cases h0 : 0 ≤ x
  · by_cases hs : x.toNat < contents.size
    · simp [h0, hs, Array.getElem!_eq_getD, Array.getD]
    · simp [h0, hs, List.getElem?_eq_none]
  · simp [h0]

/-- The clock-controlled commit: on an edge the new image, otherwise the prior
image EXACTLY -- not a rebuilt one. -/
def memCommit (fired : Bool) (newImg prior : MemImg) : MemImg :=
  if fired then newImg else prior

/-- **An inactive clock holds the prior image, word for word.** -/
@[simp] theorem memCommit_inactive (newImg prior : MemImg) :
    memCommit false newImg prior = prior := by simp [memCommit]

@[simp] theorem memCommit_active (newImg prior : MemImg) :
    memCommit true newImg prior = newImg := by simp [memCommit]

/-- **The commit denotes `srcMemNext`.**  Given that the committed image denotes
what the reference's `rho m.nextImg` does, the two agree on BOTH branches --
including the inactive one, where both hold the prior state image. -/
theorem memCommit_denote (e : ClockEdges) (s : StateM) (idx : Nat) (m : MemoryDesc)
    (newImg : MemImg) (nextMem : Int → BV) (hnew : MemImg.denote newImg = nextMem) :
    MemImg.denote (memCommit (fires e m.clock) newImg (srcMemImg s idx))
      = (if fires e m.clock then nextMem
         else ((StateM.denote s).mems[idx]?.getD (fun _ => mk_bv 0 0))) := by
  unfold memCommit
  cases h : fires e m.clock
  · simpa using srcMemImg_denote s idx
  · simpa using hnew

/-- The whole memory array for one step, each image committed on ITS OWN clock. -/
def stepMems (e : ClockEdges) (D : DesignCert) (s : StateM) (newImgs : Array MemImg) :
    Array MemImg :=
  D.memories.mapIdx fun idx m =>
    memCommit (fires e m.clock) (newImgs[idx]?.getD (srcMemImg s idx)) (srcMemImg s idx)

@[simp] theorem stepMems_size (e : ClockEdges) (D : DesignCert) (s : StateM)
    (newImgs : Array MemImg) : (stepMems e D s newImgs).size = D.memories.size := by
  simp [stepMems]

/-- **No clock fires, no commit**: every image is the prior one, exactly.

This is a QUIET-BRANCH lemma only.  It is not an unconditional preservation
theorem for `stepMems` against `srcMemNext`: the active branch needs the actual
next-image correspondence (`rho m.nextImg`), which is not established here. -/
theorem stepMems_quiet (e : ClockEdges) (D : DesignCert) (s : StateM) (newImgs : Array MemImg)
    (hq : ∀ m ∈ D.memories, fires e m.clock = false) (idx : Nat)
    (h : idx < D.memories.size) :
    (stepMems e D s newImgs)[idx]! = srcMemImg s idx := by
  have hmem : D.memories[idx] ∈ D.memories := Array.getElem_mem h
  have hf : fires e (D.memories[idx]).clock = false := hq _ hmem
  simp [stepMems, Array.getElem!_eq_getD, Array.getD, h, hf, memCommit]

/-! ### A discriminating state transition through THIS path

Not a standalone primitive run: the image comes out of a `StateM` through
`srcMemImg`, the write goes through the `memWriteBE` PRIMITIVE, the result is
committed by `memCommit` on the memory's OWN clock, and the read comes back
through the `memRead` primitive from the committed state. -/

private def picoState : StateM := ⟨#[mk_bv 32 0], #[MemImg.zeroImg 5 32]⟩
private def picoMem : MemoryDesc := { aw := 5, dw := 32, nextImg := 0, clock := 0 }

/-- One step: read the image out of the state, write through the primitive,
commit on `clock 0`, and hand back the new state. -/
private def stepOnce (e : ClockEdges) (st : StateM) (a d bev : BV) (bw : Nat) : Option StateM :=
  let prior := srcMemImg st 0
  match evalPrim .memWriteBE
          [.int 32, MemImg.encMemImg prior, ofBV a, ofBV d, ofBV bev, .int (Int.ofNat bw)] with
  | .ok v =>
      match MemImg.decMemImg v with
      | some img' => some { st with mems := #[memCommit (fires e picoMem.clock) img' prior] }
      | none      => none
  | _ => none

private def readBack (st : StateM) (a : BV) : Option Val :=
  match evalPrim .memRead
          [.int 32, MemImg.encMemImg (srcMemImg st 0), ofBV a, ofBV (mk_bv 1 1)] with
  | .ok v => some v
  | _     => none

/- ACTIVE clock: the write commits and the read sees it. -/
#guard (match stepOnce #[true] picoState (mk_bv 5 7) (mk_bv 32 0xDEADBEEF) (mk_bv 4 0xF) 8 with
        | some st' => readBack st' (mk_bv 5 7) == some (ofBV (mk_bv 32 0xDEADBEEF))
        | none     => false)

/- INACTIVE clock: the same write does NOT commit; memory is unchanged. -/
#guard (match stepOnce #[false] picoState (mk_bv 5 7) (mk_bv 32 0xDEADBEEF) (mk_bv 4 0xF) 8 with
        | some st' => readBack st' (mk_bv 5 7) == some (ofBV (mk_bv 32 0))
        | none     => false)

/- …and the whole image is identical, not merely that one word. -/
#guard (match stepOnce #[false] picoState (mk_bv 5 7) (mk_bv 32 0xDEADBEEF) (mk_bv 4 0xF) 8 with
        | some st' => st'.mems == picoState.mems
        | none     => false)

/- PARTIAL mask through the same path at byte_w = 8 -- EIGHT-BIT BYTE LANES.

   CORRECTION: this was labelled "PicoRV32's 1-bit-per-byte enable".  It is not.
   `stepOnce` passes `.int 8`, so each enable bit covers an 8-bit lane.  Pico's
   emitted operator is `Op_MemWriteBE 1`, where each enable bit covers ONE BIT.
   The byte-lane case below is valid and kept; the bit-enable case follows it. -/
#guard (match stepOnce #[true] picoState (mk_bv 5 7) (mk_bv 32 0xFFFFFFFF) (mk_bv 4 1) 8 with
        | some st' => readBack st' (mk_bv 5 7) == some (ofBV (mk_bv 32 0x000000FF))
        | none     => false)

/- a NEIGHBOUR is untouched by the committed write -/
#guard (match stepOnce #[true] picoState (mk_bv 5 7) (mk_bv 32 0xDEADBEEF) (mk_bv 4 0xF) 8 with
        | some st' => readBack st' (mk_bv 5 8) == some (ofBV (mk_bv 32 0))
        | none     => false)

/- an ENABLED OUT-OF-RANGE write is refused by the primitive, so no step happens -/
#guard (stepOnce #[true] picoState (mk_bv 8 255) (mk_bv 32 0xDEADBEEF) (mk_bv 4 0xF) 8).isNone

/- PicoRV32's ACTUAL operand shape: `Op_MemWriteBE 1`, one enable BIT per data
   bit.  Mask 8 (bit 3 only) over a zero word must leave exactly 8, not 0xFF and
   not 0xFFFFFFFF -- the case that discriminates bit-enable from byte-lane. -/
#guard (match stepOnce #[true] picoState (mk_bv 5 7) (mk_bv 32 0xFFFFFFFF) (mk_bv 32 8) 1 with
        | some st' => readBack st' (mk_bv 5 7) == some (ofBV (mk_bv 32 8))
        | none     => false)

/- …and at byte_w = 1 an inactive clock still commits nothing. -/
#guard (match stepOnce #[false] picoState (mk_bv 5 7) (mk_bv 32 0xFFFFFFFF) (mk_bv 32 8) 1 with
        | some st' => st'.mems == picoState.mems
        | none     => false)

/- a ROM's initial contents survive the round trip through the state codec -/
#guard (match StateM.decStateM (StateM.encStateM ⟨#[], #[MemImg.ofMemConst 32 #[11,22,33]]⟩) with
        | some st => (match evalPrim .memRead
                        [.int 32, MemImg.encMemImg (srcMemImg st 0),
                         ofBV (mk_bv 5 2), ofBV (mk_bv 1 1)] with
                      | .ok v => v == ofBV (mk_bv 32 33) | _ => false)
        | none    => false)

end Hardware

section Audit
#audit_axioms Projection.MemImg.memGet_sound
#audit_axioms Projection.StateM.StateRelR_functional
#audit_axioms Projection.StateM.ResultRelR_functional
#audit_axioms Projection.StateM.StateRelR_encStateM
#audit_axioms Projection.StateM.ResultRelR_encResultM
#audit_axioms Projection.StateM.StateRelR_memFree
#audit_axioms Projection.StateM.decResultM_encResultM
#audit_axioms Projection.Hardware.srcMemImg_denote
#audit_axioms Projection.Hardware.ofMemConst_denote
#audit_axioms Projection.Hardware.memCommit_denote
#audit_axioms Projection.Hardware.stepMems_quiet
#audit_axioms Projection.MemImg.valMemWriteBE_eq
#audit_axioms Projection.MemImg.valMemWriteBE_disabled
#audit_axioms Projection.MemImg.valMemWriteBE_refuses_outOfRange
#audit_axioms Projection.MemImg.evalPrim_memWriteBE
#audit_axioms Projection.MemImg.valMemSet_encListG
#audit_axioms Projection.MemImg.valAllBV_encListG
#audit_axioms Projection.MemImg.valMemRead_refuses_badWords
#audit_axioms Projection.MemImg.valMemWalk_eq
#audit_axioms Projection.MemImg.valMemRead_eq
#audit_axioms Projection.MemImg.evalPrim_memRead
#audit_axioms Projection.MemImg.memSet_sound
#audit_axioms Projection.MemImg.writeChecked_sound
#audit_axioms Projection.MemImg.writeAdmissible_iff
#audit_axioms Projection.MemImg.setGo_body
#audit_axioms Projection.MemImg.cons_set_step
#audit_axioms Projection.MemImg.getGo_body
#audit_axioms Projection.MemImg.getGo_sound
#audit_axioms Projection.MemImg.cons_index_step
#audit_axioms Projection.MemImg.denote_writeEn
#audit_axioms Projection.MemImg.denote_writeBE
#audit_axioms Projection.MemImg.setAt_outOfRange
#audit_axioms Projection.MemImg.zeroImg_inRange
#audit_axioms Projection.MemImg.ofMemConst_above
#audit_axioms Projection.MemImg.decMemImg_encMemImg
#audit_axioms Projection.StateM.decStateM_encStateM
#audit_axioms Projection.StateM.denote_memFree
#audit_axioms Projection.StateM.StateRelM_functional
#audit_axioms Projection.StateM.StateRelM_denote_functional
-- the tree encoding (`tree := true`), its bridge, and the check where a tree is built
#audit_axioms Projection.MemImg.encTree_eq_fast
#audit_axioms Projection.MemImg.get_treeOf
#audit_axioms Projection.MemImg.set_treeOf
#audit_axioms Projection.MemImg.decTree_encTree
#audit_axioms Projection.MemImg.tree_false_of_two
#audit_axioms Projection.MemImg.valMemRead_encChain
#audit_axioms Projection.MemImg.valMemRead_encTree
#audit_axioms Projection.MemImg.valMemWrite_encTree
#audit_axioms Projection.MemImg.valMemWriteBE_encTree
#audit_axioms Projection.MemImg.valMemWrite_eq
#audit_axioms Projection.MemImg.valMemWrite_disabled
#audit_axioms Projection.MemImg.valMemWrite_refuses_outOfRange
#audit_axioms Projection.MemImg.ofChain?_encChain
#audit_axioms Projection.MemImg.ofChain?_refuses_badWords
#audit_axioms Projection.MemImg.ofChain?_refuses_badDefault
#audit_axioms Projection.MemImg.ofChain?_good
#audit_axioms Projection.MemImg.valMemRead_good
#audit_axioms Projection.MemImg.valMemWrite_good
#audit_axioms Projection.MemImg.valMemWriteBE_good
#audit_axioms Projection.StateM.denote_withTrees
#audit_axioms Projection.StateM.toTrees?_encStateM
#audit_axioms Projection.StateM.toTrees?_refuses
#audit_axioms Projection.StateM.memsToTrees_good
end Audit

end Projection
