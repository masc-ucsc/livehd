/-
# Dense slots: graph facts the kernel decides in O(n log n)

A legacy model's proofs state facts about its concrete graph: the topological list has
no duplicate, every node is in the node table, every dependency of a node comes before
it, every dependency is a node or a source, and the keys of a lookup tree are nodes.
Decided on the lists themselves (`List.Nodup`, `GraphRefine.DepOrderedB`, `⊆`, list
indexing) each costs the kernel a time quadratic in the graph: on a 1,000-node graph the
four facts of a bridge took 175 s of kernel time. Here each follows from a check that
makes one or two tree lookups per element or per dependency (3.6 s on that graph):

* `denseB`: a slot function maps the list onto `0 .. n-1` in order. Then
  `l.map slot = List.range l.length` (`dense_of_denseB`), the list has no duplicate
  (`nodup_of_dense`), and the element at position `i` has slot `i`.
* `depsSlotB`: every dependency of the node at position `i` has a slot below `i` or at
  least `n`. With `dense`, no dependency is at or after its node (`depOrdered_of_slots`).
* `alignedB`: an index tree maps each position `i < n` to the list's element there and
  has no key at or above `n`. Then `BT.find idx i = l[i]?` for every `i`
  (`find_of_aligned`), and an element `d` whose slot looks up to `d` in the index tree
  is in the list (`memSlotB`, `mem_of_memSlotB`, `keys_sub_of_memSlotB`).
* `someB`, `noneB`, `lookupB`: the node table (a `BT NodeCert`) has every node, has no
  source, and holds each listed certificate at its id.

The checks look up with `findK`, `BT.find` written with the tree's recursor: the
kernel's iota rule then reduces only the subtree a lookup descends into, about six times
fewer kernel steps than `BT.find`'s structural recursion (`brecOn`). `findK_eq` says
they agree, so every fact is stated about `BT.find` (the graph's own `nodes`). The checks
are for the kernel only (`decide +kernel`), never run, so they are `noncomputable`: the
code generator does not compile a recursor. No compiled code is trusted.
-/
import LeanSemanticPrimitives.Translation.GraphRefine
import LeanSemanticPrimitives.Translation.LookupTree
import LeanSemanticPrimitives.Projection.AxiomGate

-- The facts compare node certificates (`lookupB`); legacy WF proofs did this before.
deriving instance DecidableEq for NodeCert

namespace DenseSlots
open OpBridge GraphRefine

noncomputable section

/-- `BT.find` by the recursor (see the module header). -/
def findK {α : Type} (t : BT α) (n : Nat) : Option α :=
  BT.rec (motive := fun _ => Option α) none
    (fun k v _ _ rlo rhi => cond (Nat.blt n k) rlo (cond (Nat.beq n k) (some v) rhi)) t

theorem findK_eq {α : Type} (t : BT α) (n : Nat) : findK t n = BT.find t n := by
  induction t with
  | lf => rfl
  | nd k v lo hi ihlo ihhi =>
    show cond (Nat.blt n k) (findK lo n) (cond (Nat.beq n k) (some v) (findK hi n)) =
      (if n < k then BT.find lo n else if n = k then some v else BT.find hi n)
    rw [ihlo, ihhi]
    by_cases h1 : n < k
    · have hb : Nat.blt n k = true := by simp [Nat.blt_eq, h1]
      simp [h1, hb]
    · have hb : Nat.blt n k = false := by cases h : Nat.blt n k <;> simp_all [Nat.blt_eq] <;> omega
      by_cases h2 : n = k
      · subst h2; simp [hb]
      · have hb2 : Nat.beq n k = false := by cases h : Nat.beq n k <;> simp_all [Nat.beq_eq]
        simp [h1, h2, hb, hb2]

/-- A slot function: the tree's value at `n`, or `dflt` off the tree. -/
def slotK (t : BT Nat) (dflt n : Nat) : Nat := (findK t n).getD dflt

/-! ## A dense slot function -/

/-- From position `i` on, the element at each position has that position as its slot. -/
def denseB (slot : Nat → Nat) : List Nat → Nat → Bool
  | [], _ => true
  | x :: xs, i => Nat.beq (slot x) i && denseB slot xs (i + 1)

theorem dense_of_denseB_from (slot : Nat → Nat) :
    ∀ (l : List Nat) (i : Nat), denseB slot l i = true → l.map slot = List.range' i l.length
  | [], _, _ => rfl
  | x :: xs, i, h => by
    simp only [denseB, Bool.and_eq_true, Nat.beq_eq] at h
    rw [List.map_cons, List.length_cons, List.range'_succ, h.1,
      dense_of_denseB_from slot xs (i + 1) h.2]

theorem dense_of_denseB (slot : Nat → Nat) (l : List Nat) (h : denseB slot l 0 = true) :
    l.map slot = List.range l.length := by
  rw [List.range_eq_range']; exact dense_of_denseB_from slot l 0 h

/-- A list that a slot function maps onto `0 .. n-1` in order has no duplicate. -/
theorem nodup_of_dense (l : List Nat) (slot : Nat → Nat)
    (h : l.map slot = List.range l.length) : l.Nodup := by
  have hm : (l.map slot).Nodup := by rw [h]; exact List.nodup_range
  exact List.Pairwise.of_map slot (fun a b hab he => hab (he ▸ rfl)) hm

/-! ## The node table -/

/-- The dependencies of node `x` in the node table `t` (`depopts_of` by `findK`). -/
def depsK (t : BT NodeCert) (x : Nat) : List Nat :=
  match findK t x with
  | some c => c.deps
  | none => []

theorem depopts_of_eq (G : GraphCert) (t : BT NodeCert) (hG : ∀ m, G.nodes m = BT.find t m)
    (x : Nat) : depopts_of G x = depsK t x := by
  unfold depopts_of depsK; rw [hG, findK_eq]; cases BT.find t x <;> rfl

/-- Every listed id is in the node table. -/
def someB (t : BT NodeCert) (l : List Nat) : Bool := l.all fun n => (findK t n).isSome

theorem some_of_someB (G : GraphCert) (t : BT NodeCert) (hG : ∀ m, G.nodes m = BT.find t m)
    (l : List Nat) (h : someB t l = true) : ∀ n ∈ l, (G.nodes n).isSome := by
  intro n hn
  rw [hG, ← findK_eq]
  exact List.all_eq_true.mp h n hn

/-- No listed id is in the node table. -/
def noneB (t : BT NodeCert) (l : List Nat) : Bool := l.all fun n => (findK t n).isNone

theorem none_of_noneB (G : GraphCert) (t : BT NodeCert) (hG : ∀ m, G.nodes m = BT.find t m)
    (l : List Nat) (h : noneB t l = true) : ∀ n ∈ l, G.nodes n = none := by
  intro n hn
  rw [hG, ← findK_eq]
  exact Option.isNone_iff_eq_none.mp (List.all_eq_true.mp h n hn)

/-- The node table holds each listed certificate at its id. -/
def lookupB (t : BT NodeCert) (cs : List NodeCert) : Bool :=
  cs.all fun c => decide (findK t c.nid = some c)

theorem lookup_of_lookupB (G : GraphCert) (t : BT NodeCert) (hG : ∀ m, G.nodes m = BT.find t m)
    (cs : List NodeCert) (h : lookupB t cs = true) : ∀ c ∈ cs, G.nodes c.nid = some c := by
  intro c hc
  rw [hG, ← findK_eq]
  exact of_decide_eq_true (List.all_eq_true.mp h c hc)

/-! ## Dependency order -/

/-- From position `i` of the list on: every dependency of each node has a slot below the
node's position or at least `n` (the list's length). -/
def depsSlotB (t : BT NodeCert) (slot : Nat → Nat) (n : Nat) : List Nat → Nat → Bool
  | [], _ => true
  | x :: xs, i =>
    (depsK t x).all (fun d => Nat.blt (slot d) i || Nat.ble n (slot d)) &&
      depsSlotB t slot n xs (i + 1)

theorem depOrdered_of_slots_from (G : GraphCert) (t : BT NodeCert)
    (hG : ∀ m, G.nodes m = BT.find t m) (slot : Nat → Nat) (n : Nat) :
    ∀ (l : List Nat) (i : Nat), l.map slot = List.range' i l.length → i + l.length = n →
      depsSlotB t slot n l i = true → DepOrdered G l
  | [], _, _, _, _ => trivial
  | x :: xs, i, hm, hn, h => by
    have hm' := hm
    rw [List.length_cons, List.range'_succ, List.map_cons, List.cons.injEq] at hm'
    simp only [depsSlotB, Bool.and_eq_true, List.all_eq_true] at h
    simp only [List.length_cons] at hn
    refine ⟨fun d hd hmem => ?_,
      depOrdered_of_slots_from G t hG slot n xs (i + 1) hm'.2 (by omega) h.2⟩
    have hr : slot d ∈ List.range' i (xs.length + 1) := by
      rw [← List.length_cons (a := x), ← hm]
      exact List.mem_map_of_mem hmem
    rw [List.mem_range'_1] at hr
    rw [depopts_of_eq G t hG] at hd
    have hc := h.1 d hd
    simp only [Bool.or_eq_true, Nat.blt_eq, Nat.ble_eq] at hc
    omega

/-- Every dependency comes before its node, from a dense slot function and one check
per dependency. -/
theorem depOrdered_of_slots (G : GraphCert) (t : BT NodeCert)
    (hG : ∀ m, G.nodes m = BT.find t m) (l : List Nat) (slot : Nat → Nat)
    (dense : l.map slot = List.range l.length)
    (h : depsSlotB t slot l.length l 0 = true) : DepOrdered G l :=
  depOrdered_of_slots_from G t hG slot l.length l 0 (by rw [dense, List.range_eq_range'])
    (by simp) h

/-! ## Membership through an index tree -/

/-- Every key of the tree is below `n`. -/
def keysBelowB {α : Type} (t : BT α) (n : Nat) : Bool :=
  BT.rec (motive := fun _ => Bool) true (fun k _ _ _ rlo rhi => Nat.blt k n && rlo && rhi) t

theorem keys_below {α : Type} (t : BT α) (n : Nat) (h : keysBelowB t n = true) :
    ∀ k ∈ BT.keys t, k < n := by
  induction t with
  | lf => intro k hk; cases hk
  | nd k v lo hi ihlo ihhi =>
    change (Nat.blt k n && keysBelowB lo n && keysBelowB hi n) = true at h
    simp only [Bool.and_eq_true, Nat.blt_eq] at h
    intro j hj
    simp only [BT.keys, List.mem_cons, List.mem_append] at hj
    rcases hj with rfl | hj | hj
    · exact h.1.1
    · exact ihlo h.1.2 j hj
    · exact ihhi h.2 j hj

/-- From position `i` on, the index tree looks each position up to the element there. -/
def alignedFromB (idx : BT Nat) : List Nat → Nat → Bool
  | [], _ => true
  | x :: xs, i => decide (findK idx i = some x) && alignedFromB idx xs (i + 1)

/-- The index tree `idx` holds the list: position `i < n` looks up to the element at
`i`, and no key is at or above `n`. -/
def alignedB (idx : BT Nat) (l : List Nat) : Bool :=
  alignedFromB idx l 0 && keysBelowB idx l.length

theorem find_of_alignedFrom (idx : BT Nat) :
    ∀ (l : List Nat) (i : Nat), alignedFromB idx l i = true →
      ∀ j, j < l.length → BT.find idx (i + j) = l[j]?
  | [], _, _, j, hj => absurd hj (Nat.not_lt_zero j)
  | x :: xs, i, h, j, hj => by
    simp only [alignedFromB, Bool.and_eq_true, decide_eq_true_eq] at h
    cases j with
    | zero => rw [Nat.add_zero, ← findK_eq, h.1]; rfl
    | succ j =>
      simp only [List.length_cons] at hj
      rw [show i + (j + 1) = (i + 1) + j by omega,
        find_of_alignedFrom idx xs (i + 1) h.2 j (by omega)]
      rfl

theorem find_of_aligned {idx : BT Nat} {l : List Nat} (h : alignedB idx l = true)
    (i : Nat) : BT.find idx i = l[i]? := by
  simp only [alignedB, Bool.and_eq_true] at h
  by_cases hi : i < l.length
  · have := find_of_alignedFrom idx l 0 h.1 i hi
    rwa [Nat.zero_add] at this
  · have hk : i ∉ BT.keys idx := fun hk => hi (keys_below idx l.length h.2 i hk)
    rw [BT.find_eq_none idx i hk, List.getElem?_eq_none (Nat.le_of_not_lt hi)]

theorem mem_of_find_aligned {idx : BT Nat} {l : List Nat} (h : alignedB idx l = true)
    {j d : Nat} (hf : BT.find idx j = some d) : d ∈ l := by
  rw [find_of_aligned h] at hf
  exact List.mem_of_getElem? hf

/-- Every element of `ds` leads back to itself: its slot looks up to it in the index tree. -/
def memSlotB (idx : BT Nat) (slot : Nat → Nat) (ds : List Nat) : Bool :=
  ds.all fun d => decide (findK idx (slot d) = some d)

theorem mem_of_memSlotB {idx : BT Nat} {l : List Nat} (slot : Nat → Nat)
    (ha : alignedB idx l = true) {ds : List Nat} (h : memSlotB idx slot ds = true) :
    ∀ d ∈ ds, d ∈ l := by
  intro d hd
  have hf := of_decide_eq_true (List.all_eq_true.mp h d hd)
  rw [findK_eq] at hf
  exact mem_of_find_aligned ha hf

theorem keys_sub_of_memSlotB {α : Type} (t : BT α) {idx : BT Nat} {l : List Nat}
    (slot : Nat → Nat) (ha : alignedB idx l = true) (h : memSlotB idx slot (BT.keys t) = true) :
    BT.keys t ⊆ l :=
  fun d hd => mem_of_memSlotB slot ha h d hd

end

end DenseSlots

/-! ## Self-tests: each check accepts its fixture and refuses a broken one (kernel decisions) -/

namespace DenseSlots.Test
open OpBridge

-- a list of three sparse ids, its slot tree (id -> position) and index tree (position -> id)
private def L : List Nat := [2000000000, 7, 900000000]
private def slots : BT Nat := .nd 900000000 2 (.nd 7 1 .lf .lf) (.nd 2000000000 0 .lf .lf)
private def idx : BT Nat := .nd 1 7 (.nd 0 2000000000 .lf .lf) (.nd 2 900000000 .lf .lf)
private noncomputable def slot (n : Nat) : Nat := slotK slots 3 n

example : denseB slot L 0 = true := by decide +kernel
example : denseB slot [7, 7] 0 = false := by decide +kernel            -- a duplicate
example : denseB slot [7, 2000000000, 900000000] 0 = false := by decide +kernel  -- out of order
example : alignedB idx L = true := by decide +kernel
example : alignedB (.nd 1 900000000 (.nd 0 2000000000 .lf .lf) (.nd 2 7 .lf .lf)) L = false := by
  decide +kernel                                                        -- two ids swapped
example : alignedB (.nd 1 7 (.nd 0 2000000000 .lf .lf) (.nd 2 900000000 .lf (.nd 3 8 .lf .lf))) L = false := by
  decide +kernel                                                        -- a key at n
example : memSlotB idx slot [7, 2000000000, 7] = true := by decide +kernel
example : memSlotB idx slot [8] = false := by decide +kernel           -- not in the list
example : memSlotB idx (fun _ => 1) [2000000000] = false := by decide +kernel  -- a slot leading elsewhere
example : ∀ d ∈ [7, 900000000], d ∈ L :=
  mem_of_memSlotB (idx := idx) slot (by decide +kernel) (by decide +kernel)
example : L.Nodup := nodup_of_dense L slot (dense_of_denseB slot L (by decide +kernel))

-- dependency order on a two-node graph: node 5 reads node 4 and a source
private def nodes : BT NodeCert :=
  .nd 5 { nid := 5, op := .Op_Not, width := 1, deps := [4] }
    (.nd 4 { nid := 4, op := .Op_Not, width := 1, deps := [100] } .lf .lf) .lf
private def topoSlots : BT Nat := .nd 5 1 (.nd 4 0 .lf .lf) .lf
private noncomputable def tslot (n : Nat) : Nat := slotK topoSlots 2 n
example : depsSlotB nodes tslot 2 [4, 5] 0 = true := by decide +kernel
example : depsSlotB nodes (slotK (.nd 5 0 (.nd 4 1 .lf .lf) .lf) 2) 2 [5, 4] 0 = false := by
  decide +kernel                                                        -- 5 before the 4 it reads
example : someB nodes [4, 5] = true ∧ someB nodes [6] = false ∧ noneB nodes [100] = true := by
  decide +kernel
example : lookupB nodes [{ nid := 4, op := .Op_Not, width := 1, deps := [100] }] = true ∧
    lookupB nodes [{ nid := 4, op := .Op_Not, width := 2, deps := [100] }] = false := by
  decide +kernel

end DenseSlots.Test

-- Axiom gate: each theorem rests on the standard axioms only.
#audit_axioms DenseSlots.findK_eq
#audit_axioms DenseSlots.dense_of_denseB
#audit_axioms DenseSlots.nodup_of_dense
#audit_axioms DenseSlots.depopts_of_eq
#audit_axioms DenseSlots.some_of_someB
#audit_axioms DenseSlots.none_of_noneB
#audit_axioms DenseSlots.lookup_of_lookupB
#audit_axioms DenseSlots.depOrdered_of_slots
#audit_axioms DenseSlots.keys_below
#audit_axioms DenseSlots.find_of_aligned
#audit_axioms DenseSlots.mem_of_find_aligned
#audit_axioms DenseSlots.mem_of_memSlotB
#audit_axioms DenseSlots.keys_sub_of_memSlotB
