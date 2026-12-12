/-
`Check.RefMapWireN` -- N checked designs wired by several channels refine the wired product of their
specs (theory extension 2 of the AXI plan, on certificates; generalizes `refmap_wire1`).

The leaves are indexed by `Nat` (`LeafR`): a design, its spec certificate, its map, the spec's own
map (its facts' map), its initial runtime state and its inputs. A **schedule** lists, once per
cycle, every slot of every leaf, each either alone (`solo i s`: leaf `i`'s slot `s`) or as one end of
a wire (`wire i s j t f`: leaf `i`'s slot `s` and leaf `j`'s slot `t` are the two ends of one
handshake; leaf `j`'s response words are `f` of leaf `i`'s observed words and response words).
Product channel `k` is schedule entry `k` (`schedPD`).

- `schedEvs`: one cycle of the product: the entries whose slot fires, in schedule order.
- `proj_sched`: when the schedule lists each leaf's slots exactly once and in the leaf's own order
  (`Covers`), each wire's two ends fire together (`hfire`) and the consumer's response words are what
  `f` makes of the producer's (`hword`), the product cycle projects onto every leaf's cycle.
- **`refmap_wireN`**: from the leaves' verdicts and their specs' Moore facts (any route; the Moore-
  only facts suffice), every cycle's assumptions of every leaf, and the wiring hypotheses, the
  product run (`schedExec`: the leaves' map states, the scheduled events) refines `Theory.Spec.prodN`
  of the leaves' channel specs, joined by the schedule.

What it fixes for every leaf's `.refmap`: the wire's two slots name the same handshake (`hfire`), the
consumer's `resp:` words are the producer's `obs:`/`resp:` words as `f` says (`hword`), and the
slots of all leaves can be listed in one order that keeps each leaf's own order (`Covers`). The
assumptions are discharged by `Theory.ag_inductionN` with the causal guarantees
(`Check.guar_causal`, `Check.good_of_port`). Mathlib-free.
-/
import HDLProof.Check.RefMapWire
import HDLProof.Check.RefMapCausal
import HDLProof.Theory.WireN

open Projection
namespace HDLProof.Check
open HDLProof.Sym HDLProof.Kit Std.Tactic.BVDecide Projection.MemProjection Projection.Hw
  Projection.HwMem Compiler

/-- A leaf of a wired system: a checked design with its spec, its map `sp`, the map its spec's
facts were checked on (`spF`), its initial state and its inputs. -/
structure LeafR where
  DI  : DesignCert
  DS  : DesignCert
  sp  : RefMapSpec
  spF : RefMapSpec
  s0  : StateM
  ins : Nat → RuntimeInput

/-- Where a consumer's response word comes from: the producer's observed word `k`, or its response
word `k`. -/
inductive WSrc where
  | obs (k : Nat)
  | resp (k : Nat)
  /-- the producer's observed word `a` when its observed word `g` is nonzero, else its response word
  `b`: a word the producer presents only in some events (read data compared only on the watched word,
  `a` the data guarded by `g`, `b` the whole data) passed on as the consumer's response -/
  | gated (g a b : Nat)
  deriving DecidableEq, Repr

/-- The wire's translation: the consumer's response words from the producer's observed words `o`
and response words `r`. -/
def wireF (srcs : List WSrc) : List Int → List Int → List Int := fun o r =>
  srcs.map fun s => match s with
    | .obs k => o.getD k 0
    | .resp k => r.getD k 0
    | .gated g a b => if o.getD g 0 ≠ 0 then o.getD a 0 else r.getD b 0

/-- A schedule entry: a leaf's slot alone, or the two ends of a wire (the consumer's response words
are `wireF srcs` of the producer's words). -/
inductive SchedE where
  | solo (i s : Nat)
  | wire (i s j t : Nat) (srcs : List WSrc)
  deriving DecidableEq, Repr

/-- Leaf `i`'s slots in one schedule entry. -/
def SchedE.slotsOf (i : Nat) : SchedE → List Nat
  | .solo i' s => if i' = i then [s] else []
  | .wire i' s j t _ => (if i' = i then [s] else []) ++ (if j = i then [t] else [])

/-- The schedule names leaves below `N` only. -/
def SchedBelow (N : Nat) (sched : List SchedE) : Prop :=
  ∀ e ∈ sched, match e with
    | .solo i _ => i < N
    | .wire i _ j _ _ => i < N ∧ j < N

/-- The schedule lists each of the `N` leaves' slots exactly once, in the leaf's order. -/
def Covers (L : Nat → LeafR) (N : Nat) (sched : List SchedE) : Prop :=
  ∀ i, i < N → sched.flatMap (SchedE.slotsOf i) = List.range (L i).sp.slots.length

/-- Every wire joins two different leaves. -/
def WiresApart (sched : List SchedE) : Prop :=
  ∀ e ∈ sched, ∀ i s j t (f : List WSrc), e = SchedE.wire i s j t f → i ≠ j

/-- `WiresApart`, as a Bool. -/
def wiresApartB (sched : List SchedE) : Bool :=
  sched.all fun e => match e with
    | .wire i _ j _ _ => i != j
    | .solo _ _ => true

theorem wiresApart_of {sched : List SchedE} (h : wiresApartB sched = true) : WiresApart sched := by
  intro e he i s j t f hef
  have := (List.all_eq_true.mp h) e he
  subst hef
  simpa using this

/-- `SchedBelow`, as a Bool. -/
def schedBelowB (N : Nat) (sched : List SchedE) : Bool :=
  sched.all fun e => match e with
    | .wire i _ j _ _ => decide (i < N) && decide (j < N)
    | .solo i _ => decide (i < N)

theorem schedBelow_of {N : Nat} {sched : List SchedE} (h : schedBelowB N sched = true) :
    SchedBelow N sched := by
  intro e he
  have := (List.all_eq_true.mp h) e he
  cases e with
  | solo i s => simpa using this
  | wire i s j t f => simpa using this


/-- The leaves' channel specs. -/
noncomputable def leafSpecs (L : Nat → LeafR) (i : Nat) : Theory.Spec StateM Nat (List Int) (List Int) :=
  specOf (L i).DS (L i).spF

/-- Product channel `k`: schedule entry `k`, on its slots' channels. -/
def schedPD (L : Nat → LeafR) (sched : List SchedE) (k : Nat) :
    Option (Theory.PDesc Nat (List Int) (List Int)) :=
  match sched[k]? with
  | some (.solo i s) => ((L i).sp.slots[s]?).map fun sl => .solo i sl.chan
  | some (.wire i s j t f) =>
      ((L i).sp.slots[s]?).map fun sl => .wire i sl.chan j ((((L j).sp.slots[t]?).map (·.chan)).getD 0) (wireF f)
  | none => none

/-- The ports of leaf `i` at cycle `n`. -/
def leafPorts (L : Nat → LeafR) (i n : Nat) : Ports := portsR (L i).DI (StateM.denote (L i).s0) (L i).ins n

/-- The event of schedule entry `e`, product channel `k`, at cycle `n`, if its slot fires. -/
def entryEv (L : Nat → LeafR) (n k : Nat) : SchedE → Option (Theory.Ev Nat (List Int))
  | .solo i s | .wire i s _ _ _ =>
      match (L i).sp.slots[s]? with
      | some sl => if sl.kind.bit (leafPorts L i n) then some (k, respOf (leafPorts L i n) sl) else none
      | none => none

/-- The product events of the entries from product channel `m` on, at cycle `n`. -/
def evsFrom (L : Nat → LeafR) (n : Nat) : Nat → List SchedE → List (Theory.Ev Nat (List Int))
  | _, [] => []
  | m, e :: es => (match entryEv L n m e with | some ev => [ev] | none => []) ++ evsFrom L n (m + 1) es

/-- One cycle of the product. -/
def schedEvs (L : Nat → LeafR) (sched : List SchedE) (n : Nat) : List (Theory.Ev Nat (List Int)) :=
  evsFrom L n 0 sched

/-- The leaves' map states at cycle `n` (from `N` on: the default state). -/
noncomputable def leafStates (L : Nat → LeafR) (N n : Nat) : Nat → StateM := fun i =>
  if i < N then alphaSt (L i).sp (refOut (L i).DI (StateM.denote (L i).s0) (L i).ins n) else default

/-- The product run of `N` leaves: the leaves' map states, the scheduled events. -/
noncomputable def schedExec (L : Nat → LeafR) (sched : List SchedE) (N R0 : Nat) :
    Theory.Exec (Nat → StateM) Nat (List Int) where
  R0 := R0
  arch n := leafStates L N n
  evs n := schedEvs L sched n

/-! ## One cycle projects onto every leaf's cycle -/

theorem range'_cons_head {a n s : Nat} {l : List Nat} (h : List.range' a n = s :: l) :
    s = a ∧ n ≠ 0 ∧ l = List.range' (a + 1) (n - 1) := by
  cases n with
  | zero => simp at h
  | succ n =>
    simp only [List.range'_succ, List.cons.injEq] at h
    exact ⟨h.1.symm, by omega, by rw [← h.2]; simp⟩

theorem evsL_drop_cons {C : Ports} {l : List SlotS} {p : Nat} {sl : SlotS} (h : l[p]? = some sl) :
    evsL C (l.drop p) = (if sl.kind.bit C then [(sl.chan, respOf C sl)] else []) ++ evsL C (l.drop (p + 1)) := by
  have hp : p < l.length := (List.getElem?_eq_some_iff.mp h).1
  rw [List.drop_eq_getElem_cons hp, (List.getElem?_eq_some_iff.mp h).2]
  rfl

theorem evsL_take_succ {C : Ports} {l : List SlotS} {p : Nat} {sl : SlotS} (h : l[p]? = some sl) :
    evsL C (l.take (p + 1)) = evsL C (l.take p) ++ (if sl.kind.bit C then [(sl.chan, respOf C sl)] else []) := by
  rw [List.take_succ, h, evsL_append]
  simp [evsL]

theorem getElem?_of_drop {α : Type} {l : List α} {m : Nat} {x : α} {xs : List α}
    (h : l.drop m = x :: xs) : l[m]? = some x := by
  have := congrArg (·[0]?) h
  simpa [List.getElem?_drop] using this

theorem drop_succ_of_drop {α : Type} {l : List α} {m : Nat} {x : α} {xs : List α}
    (h : l.drop m = x :: xs) : l.drop (m + 1) = xs := by
  rw [← List.drop_drop, h]; rfl

section
variable {L : Nat → LeafR} {sched : List SchedE} {n : Nat}

/-- The core induction over a suffix of the schedule (from product channel `m`), with `p i` slots of
leaf `i` already consumed and the product state the leaves' chain states after them. -/
theorem proj_from {N : Nat}
    (hann : ∀ i, i < N → (leafSpecs L i).annot (alphaSt (L i).sp (refOut (L i).DI (StateM.denote (L i).s0) (L i).ins n))
        (evsL (leafPorts L i n) (L i).sp.slots) = obsL (leafPorts L i n) (L i).sp.slots)
    (hfire : ∀ e ∈ sched, ∀ i s j t (f : List WSrc) sl tl, e = SchedE.wire i s j t f → (L i).sp.slots[s]? = some sl →
      (L j).sp.slots[t]? = some tl → tl.kind.bit (leafPorts L j n) = sl.kind.bit (leafPorts L i n))
    (hword : ∀ e ∈ sched, ∀ i s j t (f : List WSrc) sl tl, e = SchedE.wire i s j t f → (L i).sp.slots[s]? = some sl →
      (L j).sp.slots[t]? = some tl → sl.kind.bit (leafPorts L i n) = true →
      respOf (leafPorts L j n) tl = wireF f (obsOf (leafPorts L i n) sl) (respOf (leafPorts L i n) sl))
    (hapart : WiresApart sched) (hN : SchedBelow N sched) :
    ∀ (es : List SchedE) (m : Nat) (σ : Nat → StateM) (p : Nat → Nat), sched.drop m = es →
      (∀ i, i < N → es.flatMap (SchedE.slotsOf i) = List.range' (p i) ((L i).sp.slots.length - p i)) →
      (∀ i, i < N → σ i = (leafSpecs L i).run (alphaSt (L i).sp (refOut (L i).DI (StateM.denote (L i).s0) (L i).ins n))
        (evsL (leafPorts L i n) ((L i).sp.slots.take (p i)))) →
      ∀ i, i < N → Theory.projN (leafSpecs L) (schedPD L sched) i σ (evsFrom L n m es)
        = evsL (leafPorts L i n) ((L i).sp.slots.drop (p i))
  | [], m, σ, p, _, hcov, _, i, hiN => by
    have h := hcov i hiN
    simp only [List.flatMap_nil] at h
    have hz : (L i).sp.slots.length - p i = 0 := by
      cases hq : (L i).sp.slots.length - p i with
      | zero => rfl
      | succ q => rw [hq, List.range'_succ] at h; cases h
    have : (L i).sp.slots.drop (p i) = [] := List.drop_eq_nil_of_le (by omega)
    rw [this]; rfl
  | e :: es, m, σ, p, hdrop, hcov, hσ, i, hiN => by
    have hm : sched[m]? = some e := getElem?_of_drop hdrop
    have hdrop' : sched.drop (m + 1) = es := drop_succ_of_drop hdrop
    have hesm : e ∈ sched := List.mem_of_getElem? hm
    cases e with
    | solo i0 s =>
      -- leaf i0's next slot is s
      have hi0N : i0 < N := by have := hN _ hesm; simpa using this
      have hc0 := hcov i0 hi0N
      simp only [List.flatMap_cons, SchedE.slotsOf, if_true, List.singleton_append] at hc0
      obtain ⟨hs, hpos, hrest0⟩ := range'_cons_head hc0.symm
      have hslen : s < (L i0).sp.slots.length := by omega
      obtain ⟨sl, hsl⟩ : ∃ sl, (L i0).sp.slots[s]? = some sl := ⟨_, List.getElem?_eq_getElem hslen⟩
      let p' : Nat → Nat := fun x => if x = i0 then p x + 1 else p x
      have hcov' : ∀ x, x < N → es.flatMap (SchedE.slotsOf x) = List.range' (p' x) ((L x).sp.slots.length - p' x) := by
        intro x hxN
        by_cases hx : x = i0
        · subst hx; simp only [p', if_true]; rw [hrest0, Nat.sub_sub]
        · have := hcov x hxN
          simp only [List.flatMap_cons, SchedE.slotsOf, show i0 ≠ x from fun e => hx e.symm, if_false,
            List.nil_append] at this
          simp only [p', hx, if_false]; exact this
      have hpd : schedPD L sched m = some (.solo i0 sl.chan) := by
        simp [schedPD, hm, hsl]
      by_cases hf : sl.kind.bit (leafPorts L i0 n) = true
      · -- the slot fires: one product event
        have hev : evsFrom L n m (.solo i0 s :: es) = (m, respOf (leafPorts L i0 n) sl) :: evsFrom L n (m + 1) es := by
          simp [evsFrom, entryEv, hsl, hf]
        let σ' := (Theory.Spec.prodN (leafSpecs L) (schedPD L sched)).δ σ m (respOf (leafPorts L i0 n) sl)
        have hσ' : ∀ x, x < N → σ' x = (leafSpecs L x).run (alphaSt (L x).sp (refOut (L x).DI (StateM.denote (L x).s0) (L x).ins n))
            (evsL (leafPorts L x n) ((L x).sp.slots.take (p' x))) := by
          intro x hxN
          simp only [σ', Theory.Spec.prodN, hpd]
          by_cases hx : x = i0
          · subst hx
            rw [Theory.upd_same]
            simp only [p', if_true]
            rw [hs] at hsl
            rw [evsL_take_succ hsl, if_pos hf, Theory.Spec.run_append, ← hσ x hxN]
            rfl
          · rw [Theory.upd_ne _ _ hx, hσ x hxN]; simp [p', hx]
        have ih := proj_from hann hfire hword hapart hN es (m + 1) σ' p' hdrop' hcov' hσ' i hiN
        rw [hev]
        simp only [Theory.projN, hpd]
        by_cases hi : i0 = i
        · subst hi
          simp only [if_true]
          rw [ih]
          simp only [p', if_true]
          rw [hs] at hsl
          rw [evsL_drop_cons hsl, if_pos hf]
          rfl
        · simp only [hi, if_false]
          rw [ih]; simp [p', show i ≠ i0 from fun e => hi e.symm]
      · -- the slot does not fire: no product event
        have hf' : sl.kind.bit (leafPorts L i0 n) = false := by simpa using hf
        have hev : evsFrom L n m (.solo i0 s :: es) = evsFrom L n (m + 1) es := by
          simp [evsFrom, entryEv, hsl, hf']
        have hσ' : ∀ x, x < N → σ x = (leafSpecs L x).run (alphaSt (L x).sp (refOut (L x).DI (StateM.denote (L x).s0) (L x).ins n))
            (evsL (leafPorts L x n) ((L x).sp.slots.take (p' x))) := by
          intro x hxN
          by_cases hx : x = i0
          · subst hx
            simp only [p', if_true]
            rw [hs] at hsl
            rw [evsL_take_succ hsl, if_neg (by simp [hf']), List.append_nil, ← hσ x hxN]
          · rw [hσ x hxN]; simp [p', hx]
        rw [hev, proj_from hann hfire hword hapart hN es (m + 1) σ p' hdrop' hcov' hσ' i hiN]
        by_cases hi : i = i0
        · subst hi
          simp only [p', if_true]
          rw [hs] at hsl
          rw [evsL_drop_cons hsl (l := (L i).sp.slots), if_neg (by simp [hf']), List.nil_append]
        · simp [p', hi]
    | wire i0 s j0 t f =>
      have hij : i0 ≠ j0 := hapart _ hesm i0 s j0 t f rfl
      have hbN : i0 < N ∧ j0 < N := by have := hN _ hesm; simpa using this
      have hc0 := hcov i0 hbN.1
      simp only [List.flatMap_cons, SchedE.slotsOf, if_true, show j0 ≠ i0 from fun e => hij e.symm,
        if_false, List.append_nil, List.singleton_append] at hc0
      obtain ⟨hs, hpos, hrest0⟩ := range'_cons_head hc0.symm
      have hc1 := hcov j0 hbN.2
      simp only [List.flatMap_cons, SchedE.slotsOf, show i0 ≠ j0 from hij, if_false, if_true,
        eq_self_iff_true, ite_true, List.nil_append, List.singleton_append] at hc1
      obtain ⟨ht, hpos1, hrest1⟩ := range'_cons_head hc1.symm
      have hslen : s < (L i0).sp.slots.length := by omega
      have htlen : t < (L j0).sp.slots.length := by omega
      obtain ⟨sl, hsl⟩ : ∃ sl, (L i0).sp.slots[s]? = some sl := ⟨_, List.getElem?_eq_getElem hslen⟩
      obtain ⟨tl, htl⟩ : ∃ tl, (L j0).sp.slots[t]? = some tl := ⟨_, List.getElem?_eq_getElem htlen⟩
      let p' : Nat → Nat := fun x => if x = i0 then p x + 1 else if x = j0 then p x + 1 else p x
      have hcov' : ∀ x, x < N → es.flatMap (SchedE.slotsOf x) = List.range' (p' x) ((L x).sp.slots.length - p' x) := by
        intro x hxN
        by_cases hx : x = i0
        · subst hx; simp only [p', if_true]; rw [hrest0, Nat.sub_sub]
        · by_cases hy : x = j0
          · rw [hy]
            have e1 : p' j0 = p j0 + 1 := by simp [p', show j0 ≠ i0 from fun e => hij e.symm]
            rw [e1, hrest1, Nat.sub_sub]
          · have := hcov x hxN
            simp only [List.flatMap_cons, SchedE.slotsOf, show i0 ≠ x from fun e => hx e.symm,
              show j0 ≠ x from fun e => hy e.symm, if_false, List.nil_append] at this
            simp only [p', hx, hy, if_false]; exact this
      have hpd : schedPD L sched m = some (.wire i0 sl.chan j0 tl.chan (wireF f)) := by
        simp [schedPD, hm, hsl, htl]
      have hft := hfire _ hesm i0 s j0 t f sl tl rfl hsl htl
      by_cases hf : sl.kind.bit (leafPorts L i0 n) = true
      · have hfj : tl.kind.bit (leafPorts L j0 n) = true := by rw [hft]; exact hf
        have hev : evsFrom L n m (.wire i0 s j0 t f :: es)
            = (m, respOf (leafPorts L i0 n) sl) :: evsFrom L n (m + 1) es := by
          simp [evsFrom, entryEv, hsl, hf]
        -- the producer presents its observed words (the chain's output at its slot)
        have hobs : obsOf (leafPorts L i0 n) sl = (leafSpecs L i0).out (σ i0) sl.chan := by
          rw [hσ i0 hbN.1, ← hs]
          exact obs_at_slot hsl (hann i0 hbN.1) hf
        have hw := hword _ hesm i0 s j0 t f sl tl rfl hsl htl hf
        let σ' := (Theory.Spec.prodN (leafSpecs L) (schedPD L sched)).δ σ m (respOf (leafPorts L i0 n) sl)
        have hσ' : ∀ x, x < N → σ' x = (leafSpecs L x).run (alphaSt (L x).sp (refOut (L x).DI (StateM.denote (L x).s0) (L x).ins n))
            (evsL (leafPorts L x n) ((L x).sp.slots.take (p' x))) := by
          intro x hxN
          simp only [σ', Theory.Spec.prodN, hpd]
          by_cases hx : x = i0
          · subst hx
            rw [Theory.upd_ne _ _ hij, Theory.upd_same]
            simp only [p', if_true]
            rw [hs] at hsl
            rw [evsL_take_succ hsl, if_pos hf, Theory.Spec.run_append, ← hσ x hxN]
            rfl
          · by_cases hy : x = j0
            · subst hy
              rw [Theory.upd_same]
              simp only [p', hx, if_false, if_true]
              rw [ht] at htl
              rw [evsL_take_succ htl, if_pos hfj, Theory.Spec.run_append, ← hσ x hxN, ← hobs, ← hw]
              rfl
            · rw [Theory.upd_ne _ _ hy, Theory.upd_ne _ _ hx, hσ x hxN]; simp [p', hx, hy]
        have ih := proj_from hann hfire hword hapart hN es (m + 1) σ' p' hdrop' hcov' hσ' i hiN
        rw [hev]
        simp only [Theory.projN, hpd]
        by_cases hi : i0 = i
        · subst hi
          simp only [if_true]
          rw [ih]
          simp only [p', if_true]
          rw [hs] at hsl
          rw [evsL_drop_cons hsl, if_pos hf]
          rfl
        · by_cases hj : j0 = i
          · subst hj
            simp only [hi, if_false, if_true]
            rw [ih]
            simp only [p', show j0 ≠ i0 from fun e => hij e.symm, if_false, if_true]
            rw [ht] at htl
            rw [evsL_drop_cons htl, if_pos hfj, ← hobs, ← hw]
            rfl
          · simp only [hi, hj, if_false]
            rw [ih]; simp [p', show i ≠ i0 from fun e => hi e.symm, show i ≠ j0 from fun e => hj e.symm]
      · have hf' : sl.kind.bit (leafPorts L i0 n) = false := by simpa using hf
        have hfj' : tl.kind.bit (leafPorts L j0 n) = false := by rw [hft]; exact hf'
        have hev : evsFrom L n m (.wire i0 s j0 t f :: es) = evsFrom L n (m + 1) es := by
          simp [evsFrom, entryEv, hsl, hf']
        have hσ' : ∀ x, x < N → σ x = (leafSpecs L x).run (alphaSt (L x).sp (refOut (L x).DI (StateM.denote (L x).s0) (L x).ins n))
            (evsL (leafPorts L x n) ((L x).sp.slots.take (p' x))) := by
          intro x hxN
          by_cases hx : x = i0
          · subst hx
            simp only [p', if_true]
            rw [hs] at hsl
            rw [evsL_take_succ hsl, if_neg (by simp [hf']), List.append_nil, ← hσ x hxN]
          · by_cases hy : x = j0
            · subst hy
              simp only [p', hx, if_false, if_true]
              rw [ht] at htl
              rw [evsL_take_succ htl, if_neg (by simp [hfj']), List.append_nil, ← hσ x hxN]
            · rw [hσ x hxN]; simp [p', hx, hy]
        rw [hev, proj_from hann hfire hword hapart hN es (m + 1) σ p' hdrop' hcov' hσ' i hiN]
        by_cases hi : i = i0
        · subst hi
          simp only [p', if_true]
          rw [hs] at hsl
          rw [evsL_drop_cons hsl (l := (L i).sp.slots), if_neg (by simp [hf']), List.nil_append]
        · by_cases hj : i = j0
          · subst hj
            simp only [p', hi, if_false, if_true]
            rw [ht] at htl
            rw [evsL_drop_cons htl (l := (L i).sp.slots), if_neg (by simp [hfj']), List.nil_append]
          · simp [p', hi, hj]

/-- **One product cycle projects onto every leaf's cycle.** -/
theorem proj_sched {N : Nat} (hcov : Covers L N sched) (hN : SchedBelow N sched) (hapart : WiresApart sched)
    (hann : ∀ i, i < N → (leafSpecs L i).annot (alphaSt (L i).sp (refOut (L i).DI (StateM.denote (L i).s0) (L i).ins n))
        (evsL (leafPorts L i n) (L i).sp.slots) = obsL (leafPorts L i n) (L i).sp.slots)
    (hfire : ∀ e ∈ sched, ∀ i s j t (f : List WSrc) sl tl, e = SchedE.wire i s j t f → (L i).sp.slots[s]? = some sl →
      (L j).sp.slots[t]? = some tl → tl.kind.bit (leafPorts L j n) = sl.kind.bit (leafPorts L i n))
    (hword : ∀ e ∈ sched, ∀ i s j t (f : List WSrc) sl tl, e = SchedE.wire i s j t f → (L i).sp.slots[s]? = some sl →
      (L j).sp.slots[t]? = some tl → sl.kind.bit (leafPorts L i n) = true →
      respOf (leafPorts L j n) tl = wireF f (obsOf (leafPorts L i n) sl) (respOf (leafPorts L i n) sl)) :
    ∀ i, i < N → Theory.projN (leafSpecs L) (schedPD L sched) i (leafStates L N n) (schedEvs L sched n)
      = evsL (leafPorts L i n) (L i).sp.slots := by
  intro i hiN
  have := proj_from hann hfire hword hapart hN sched 0 (leafStates L N n) (fun _ => 0) rfl
    (fun x hx => by rw [hcov x hx, List.range_eq_range']; rfl)
    (fun x hx => by simp only [leafStates, hx, if_true, List.take_zero]; rfl) i hiN
  rw [List.drop_zero] at this
  exact this

end

/-! ## The wired product of N checked designs -/

/-- A scheduled event is on its entry's product channel, and that entry's producer slot exists. -/
theorem entryEv_some {L : Nat → LeafR} {n m : Nat} {x : SchedE} {ev : Theory.Ev Nat (List Int)}
    (h : entryEv L n m x = some ev) :
    ∃ r, ev = (m, r) ∧ match x with
      | .solo i s | .wire i s _ _ _ => ((L i).sp.slots[s]?).isSome := by
  cases x with
  | solo i s =>
    simp only [entryEv] at h
    cases hsl : (L i).sp.slots[s]? with
    | none => rw [hsl] at h; cases h
    | some sl =>
      rw [hsl] at h
      simp only at h
      split at h
      · simp only [Option.some.injEq] at h; exact ⟨_, h.symm, by simp [hsl]⟩
      · cases h
  | wire i s j t f =>
    simp only [entryEv] at h
    cases hsl : (L i).sp.slots[s]? with
    | none => rw [hsl] at h; cases h
    | some sl =>
      rw [hsl] at h
      simp only at h
      split at h
      · simp only [Option.some.injEq] at h; exact ⟨_, h.symm, by simp [hsl]⟩
      · cases h

theorem mem_entry {L : Nat → LeafR} {n m : Nat} {x : SchedE} {e : Theory.Ev Nat (List Int)}
    (he : e ∈ (match entryEv L n m x with | some ev => [ev] | none => [])) :
    entryEv L n m x = some e := by
  cases hx : entryEv L n m x with
  | none => rw [hx] at he; simp at he
  | some ev => rw [hx] at he; simp only [List.mem_singleton] at he; rw [he]

/-- Every scheduled event's product channel is described. -/
theorem schedEvs_def {L : Nat → LeafR} {sched : List SchedE} {n : Nat} :
    ∀ (es : List SchedE) (m : Nat), sched.drop m = es →
      ∀ e ∈ evsFrom L n m es, (schedPD L sched e.1).isSome
  | [], _, _, e, he => by simp [evsFrom] at he
  | x :: es, m, hdrop, e, he => by
    have hm : sched[m]? = some x := getElem?_of_drop hdrop
    have hdrop' : sched.drop (m + 1) = es := drop_succ_of_drop hdrop
    simp only [evsFrom, List.mem_append] at he
    rcases he with he | he
    · obtain ⟨r, rfl, hs⟩ := entryEv_some (mem_entry he)
      cases x with
      | solo i s =>
        simp only at hs
        obtain ⟨sl, hsl⟩ := Option.isSome_iff_exists.mp hs
        simp [schedPD, hm, hsl]
      | wire i s j t f =>
        simp only at hs
        obtain ⟨sl, hsl⟩ := Option.isSome_iff_exists.mp hs
        simp [schedPD, hm, hsl]
    · exact schedEvs_def es (m + 1) hdrop' e he

/-- A component the schedule does not name gets no event. -/
theorem projN_none {L : Nat → LeafR} {sched : List SchedE} {n N : Nat} (hN : SchedBelow N sched)
    {i : Nat} (hi : N ≤ i) :
    ∀ (es : List SchedE) (m : Nat) (σ : Nat → StateM), sched.drop m = es →
      Theory.projN (leafSpecs L) (schedPD L sched) i σ (evsFrom L n m es) = []
  | [], _, _, _ => rfl
  | x :: es, m, σ, hdrop => by
    have hm : sched[m]? = some x := getElem?_of_drop hdrop
    have hdrop' : sched.drop (m + 1) = es := drop_succ_of_drop hdrop
    have hb := hN _ (List.mem_of_getElem? hm)
    simp only [evsFrom]
    cases hev : entryEv L n m x with
    | none => simp only [List.nil_append]; exact projN_none hN hi es (m + 1) σ hdrop'
    | some ev =>
      obtain ⟨r, rfl, hs⟩ := entryEv_some hev
      simp only [List.singleton_append, Theory.projN]
      cases x with
      | solo i0 s =>
        simp only at hs hb
        obtain ⟨sl, hsl⟩ := Option.isSome_iff_exists.mp hs
        have hpd : schedPD L sched m = some (.solo i0 sl.chan) := by simp [schedPD, hm, hsl]
        simp only [hpd, show i0 ≠ i by omega, if_false]
        exact projN_none hN hi es (m + 1) _ hdrop'
      | wire i0 s j0 t f =>
        simp only at hs hb
        obtain ⟨sl, hsl⟩ := Option.isSome_iff_exists.mp hs
        have hpd : schedPD L sched m = some (.wire i0 sl.chan j0
            ((((L j0).sp.slots[t]?).map (·.chan)).getD 0) (wireF f)) := by simp [schedPD, hm, hsl]
        simp only [hpd, show i0 ≠ i by omega, show j0 ≠ i by omega, if_false]
        exact projN_none hN hi es (m + 1) _ hdrop'

/-- `execR_refines_m` from the spec's semantic Moore facts (`SpecFactsMOK`), which both a full and a
Moore-only spec facts verdict give (`SpecFactsPass.toM`, `specFactsM_pass`). -/
theorem execR_refines_f {DI DS : DesignCert} {sp : RefMapSpec} {s0 : StateM}
    (hD : RefMapPasses DI DS sp s0) (hside : specSideOK DS sp = true) (hSF : SpecFactsMOK DS sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n) :
    (execR DI sp (StateM.denote s0) ins).Refines (specOf DS sp)
    ∧ ∀ n, sp.R0 ≤ n → (specOf DS sp).annot (alphaSt sp (refOut DI (StateM.denote s0) ins n))
        (evsL (portsR DI (StateM.denote s0) ins n) sp.slots) = obsL (portsR DI (StateM.denote s0) ins n) sp.slots := by
  obtain ⟨hAS, hFD, hd⟩ := passes_parts hD hins
  obtain ⟨hX, hann⟩ := execOf_refines_m hAS hside hSF hFD (fun n => (good_ref hd n).mpr (hg n))
  rw [execOf_eq_R hd] at hX
  refine ⟨hX, fun n hn => ?_⟩
  have := hann n hn
  rw [hd n, portsAt_ref hd n] at this
  exact this

/-- A run that never moves: no events, one state. -/
def idleExec (R0 : Nat) (x : StateM) : Theory.Exec StateM Nat (List Int) :=
  ⟨R0, fun _ => x, fun _ => []⟩

/-- The leaves' runs (from `N` on: idle). -/
noncomputable def leafExec (L : Nat → LeafR) (N R0 : Nat) (i : Nat) : Theory.Exec StateM Nat (List Int) :=
  if i < N then execR (L i).DI (L i).sp (StateM.denote (L i).s0) (L i).ins else idleExec R0 default

/-- **N checked designs wired by several channels refine the wired product of their specs.** Leaf
`i < N` refines its spec certificate (`RefMapPasses`, any route), its spec has its Moore facts (on
its own map `spF`; the Moore-only facts suffice), and every cycle meets its assumptions. The
schedule lists every leaf's slots once in the leaf's order (`Covers`), names leaves below `N`,
joins different leaves by each wire, and on every cycle each wire's two ends fire together
(`hfire`) with the consumer's response words `f` of the producer's observed and response words
(`hword`): what wiring the ports gives. Then the product run (`schedExec`) refines
`Theory.Spec.prodN` of the leaves' channel specs, joined by the schedule. -/
theorem refmap_wireN {L : Nat → LeafR} {sched : List SchedE} {N R0 : Nat}
    (hD : ∀ i, i < N → RefMapPasses (L i).DI (L i).DS (L i).sp (L i).s0)
    (hF : ∀ i, i < N → specSideOK (L i).DS (L i).sp = true ∧ SpecFactsMOK (L i).DS (L i).sp)
    (hs : ∀ i, i < N → SameSpec (L i).spF (L i).sp)
    (hins : ∀ i, i < N → ∀ n, ((L i).ins n).toList.map BV.width = (L i).sp.inv.inW)
    (hg : ∀ i, i < N → ∀ n, GoodR (L i).DI (L i).sp (StateM.denote (L i).s0) (L i).ins n)
    (hR0 : ∀ i, i < N → (L i).sp.R0 = R0)
    (hcov : Covers L N sched) (hN : SchedBelow N sched) (hapart : WiresApart sched)
    (hfire : ∀ n, R0 ≤ n → ∀ e ∈ sched, ∀ i s j t (f : List WSrc) sl tl, e = SchedE.wire i s j t f →
      (L i).sp.slots[s]? = some sl → (L j).sp.slots[t]? = some tl →
      tl.kind.bit (leafPorts L j n) = sl.kind.bit (leafPorts L i n))
    (hword : ∀ n, R0 ≤ n → ∀ e ∈ sched, ∀ i s j t (f : List WSrc) sl tl, e = SchedE.wire i s j t f →
      (L i).sp.slots[s]? = some sl → (L j).sp.slots[t]? = some tl → sl.kind.bit (leafPorts L i n) = true →
      respOf (leafPorts L j n) tl = wireF f (obsOf (leafPorts L i n) sl) (respOf (leafPorts L i n) sl)) :
    (schedExec L sched N R0).Refines (Theory.Spec.prodN (leafSpecs L) (schedPD L sched)) := by
  -- each leaf refines its spec, and its cycles show what its slots show
  have hleaf : ∀ i, i < N → (execR (L i).DI (L i).sp (StateM.denote (L i).s0) (L i).ins).Refines (leafSpecs L i)
      ∧ ∀ n, R0 ≤ n → (leafSpecs L i).annot (alphaSt (L i).sp (refOut (L i).DI (StateM.denote (L i).s0) (L i).ins n))
        (evsL (leafPorts L i n) (L i).sp.slots) = obsL (leafPorts L i n) (L i).sp.slots := by
    intro i hi
    have h := execR_refines_f (hD i hi) (hF i hi).1 (hF i hi).2 (hins i hi) (hg i hi)
    simp only [leafSpecs]
    rw [specOf_same (hs i hi)]
    exact ⟨h.1, fun n hn => h.2 n (by rw [hR0 i hi]; exact hn)⟩
  have hwf : Theory.WellFormed (schedPD L sched) := by
    intro k i c j d f hk
    simp only [schedPD] at hk
    cases hm : sched[k]? with
    | none => rw [hm] at hk; cases hk
    | some e =>
      rw [hm] at hk
      cases e with
      | solo i' s =>
        simp only [Option.map_eq_some_iff] at hk
        obtain ⟨_, -, hc⟩ := hk; cases hc
      | wire i' s j' t f' =>
        simp only [Option.map_eq_some_iff] at hk
        obtain ⟨_, -, hc⟩ := hk
        cases hc
        exact hapart _ (List.mem_of_getElem? hm) i s j t _ rfl
  refine Theory.Exec.prodN_refines (XS := leafExec L N R0) hwf (fun i => ?_) (fun i => ?_) (fun n hn i => ?_)
    (fun n hn e he => schedEvs_def sched 0 rfl e he) (fun n hn i => ?_)
  · unfold leafExec
    split
    · rename_i hi; exact (hleaf i hi).1
    · intro n _; exact ⟨trivial, rfl⟩
  · unfold leafExec
    split
    · rename_i hi; show (L i).sp.R0 = R0; exact hR0 i hi
    · rfl
  · show leafStates L N n i = (leafExec L N R0 i).arch n
    unfold leafStates leafExec
    split
    · rfl
    · rfl
  · show Theory.projN (leafSpecs L) (schedPD L sched) i (leafStates L N n) (schedEvs L sched n) = (leafExec L N R0 i).evs n
    unfold leafExec
    split
    · rename_i hi
      exact proj_sched hcov hN hapart (fun x hx => (hleaf x hx).2 n hn) (hfire n hn) (hword n hn) i hi
    · rename_i hi
      exact projN_none hN (by omega) sched 0 _ rfl

/-! ## A wire's two slots, checked by evaluation on the maps' literals -/

/-- A port map: pairs (producer port, consumer port) that the wiring makes equal. -/
abbrev PortMapW := List (PortW × PortW)

def PortMapW.img (W : PortMapW) (p : PortW) : Option PortW := (W.find? (·.1 == p)).map (·.2)

theorem PortMapW.img_mem {W : PortMapW} {p q : PortW} (h : W.img p = some q) : (p, q) ∈ W := by
  unfold PortMapW.img at h
  simp only [Option.map_eq_some_iff] at h
  obtain ⟨pq, hf, rfl⟩ := h
  have hm := List.mem_of_find?_eq_some hf
  have he := List.find?_some hf
  simp only [beq_iff_eq] at he
  rw [← he]; exact hm

/-- `b` is `a` with every port read through `W`. -/
def BitE.renEq (W : PortMapW) : BitE → BitE → Bool
  | .tt, .tt => true
  | .ff, .ff => true
  | .nz p, .nz q => W.img p == some q
  | .eqc p v, .eqc q w => W.img p == some q && v == w
  | .not a, .not b => BitE.renEq W a b
  | .and a b, .and c d => BitE.renEq W a c && BitE.renEq W b d
  | .or a b, .or c d => BitE.renEq W a c && BitE.renEq W b d
  | _, _ => false

theorem BitE.renEq_bit {W : PortMapW} {C C' : Ports} (hW : ∀ pq ∈ W, pq.2.val C' = pq.1.val C) :
    ∀ (a b : BitE), BitE.renEq W a b = true → b.bit C' = a.bit C
  | .tt, .tt, _ => rfl
  | .ff, .ff, _ => rfl
  | .nz p, .nz q, h => by
      simp only [BitE.renEq, beq_iff_eq] at h
      simp only [BitE.bit, hW _ (PortMapW.img_mem h)]
  | .eqc p v, .eqc q w, h => by
      simp only [BitE.renEq, Bool.and_eq_true, beq_iff_eq] at h
      obtain ⟨h1, rfl⟩ := h
      simp only [BitE.bit, hW _ (PortMapW.img_mem h1)]
  | .not a, .not b, h => by
      simp only [BitE.renEq] at h
      simp only [BitE.bit, BitE.renEq_bit hW a b h]
  | .and a b, .and c d, h => by
      simp only [BitE.renEq, Bool.and_eq_true] at h
      simp only [BitE.bit, BitE.renEq_bit hW a c h.1, BitE.renEq_bit hW b d h.2]
  | .or a b, .or c d, h => by
      simp only [BitE.renEq, Bool.and_eq_true] at h
      simp only [BitE.bit, BitE.renEq_bit hW a c h.1, BitE.renEq_bit hW b d h.2]
  | .tt, .ff, h | .tt, .nz _, h | .tt, .eqc _ _, h | .tt, .not _, h | .tt, .and _ _, h
  | .tt, .or _ _, h => by simp [BitE.renEq] at h
  | .ff, .tt, h | .ff, .nz _, h | .ff, .eqc _ _, h | .ff, .not _, h | .ff, .and _ _, h
  | .ff, .or _ _, h => by simp [BitE.renEq] at h
  | .nz _, .tt, h | .nz _, .ff, h | .nz _, .eqc _ _, h | .nz _, .not _, h | .nz _, .and _ _, h
  | .nz _, .or _ _, h => by simp [BitE.renEq] at h
  | .eqc _ _, .tt, h | .eqc _ _, .ff, h | .eqc _ _, .nz _, h | .eqc _ _, .not _, h
  | .eqc _ _, .and _ _, h | .eqc _ _, .or _ _, h => by simp [BitE.renEq] at h
  | .not _, .tt, h | .not _, .ff, h | .not _, .nz _, h | .not _, .eqc _ _, h | .not _, .and _ _, h
  | .not _, .or _ _, h => by simp [BitE.renEq] at h
  | .and _ _, .tt, h | .and _ _, .ff, h | .and _ _, .nz _, h | .and _ _, .eqc _ _, h
  | .and _ _, .not _, h | .and _ _, .or _ _, h => by simp [BitE.renEq] at h
  | .or _ _, .tt, h | .or _ _, .ff, h | .or _ _, .nz _, h | .or _ _, .eqc _ _, h
  | .or _ _, .not _, h | .or _ _, .and _ _, h => by simp [BitE.renEq] at h

/-- The consumer's response word `m` reads, through `W`, the producer's word `srcs[m]`: an observed
word that is a whole output of the producer, read at the output's width, or a response word; for
`.gated g a b`, response word `b` (an output of the producer), whose observed word `a` is that output
read whole under the guard bit 0 of the port observed word `g` reads (bit 0, one bit wide). -/
def wordsOK (DIp : DesignCert) (W : PortMapW) (slp : SlotS) : List PortW → List WSrc → Bool
  | [], [] => true
  | pc :: pcs, s :: ss =>
      (match s with
        | .obs k => match slp.obs[k]? with
          | some w => w.lo == 0 && w.guard.isNone && W.img w.port == some pc &&
              (match w.port with
                | .out o false => (DIp.outputs[o]?.map (·.width)) == some w.len
                | _ => false)
          | none => false
        | .resp k => match slp.resp[k]? with
          | some pp => W.img pp == some pc
          | none => false
        | .gated g a b => match slp.obs[g]?, slp.obs[a]?, slp.resp[b]? with
          | some wg, some wa, some pp =>
              W.img pp == some pc && wg.lo == 0 && wg.len == 1 && wg.guard.isNone
                && wa.lo == 0 && wa.port == pp && wa.guard == some (wg.port, 0)
                && (match pp with
                  | .out o false => (DIp.outputs[o]?.map (·.width)) == some wa.len
                  | _ => false)
          | _, _, _ => false) && wordsOK DIp W slp pcs ss
  | _, _ => false

/-- **The wire check**: the consumer slot fires on the producer slot's formula read through `W`,
and its response words are `wireF srcs` of the producer's words. -/
def wireCk (DIp : DesignCert) (W : PortMapW) (slp slc : SlotS) (srcs : List WSrc) : Bool :=
  BitE.renEq W slp.kind slc.kind && wordsOK DIp W slp slc.resp srcs

theorem refOut_width {D : DesignCert} {r0 : RuntimeState} {ins : Nat → RuntimeInput} {n o : Nat}
    {b : BV} (h : (refOut D r0 ins n)[o]? = some b) : (D.outputs[o]?.map (·.width)) = some b.width := by
  simp only [refOut, interpretDesign, Array.getElem?_map, Option.map_eq_some_iff] at h
  obtain ⟨od, hod, rfl⟩ := h
  simp [hod, bv_resize_width]

theorem wordsOK_sound {DIp : DesignCert} {r0 : RuntimeState} {insP : Nat → RuntimeInput} {n : Nat}
    {W : PortMapW} {CC : Ports} (hW : ∀ pq ∈ W, pq.2.val CC = pq.1.val (portsR DIp r0 insP n))
    {slp : SlotS} :
    ∀ (pcs : List PortW) (srcs : List WSrc), wordsOK DIp W slp pcs srcs = true →
      portVals CC pcs = wireF srcs (obsOf (portsR DIp r0 insP n) slp) (respOf (portsR DIp r0 insP n) slp)
  | [], [], _ => rfl
  | pc :: pcs, s :: ss, h => by
    simp only [wordsOK, Bool.and_eq_true] at h
    obtain ⟨h1, h2⟩ := h
    have ih := wordsOK_sound hW pcs ss h2
    simp only [portVals, wireF, List.map_cons] at ih ⊢
    rw [ih]
    congr 1
    cases s with
    | obs k =>
      simp only at h1
      cases hw : slp.obs[k]? with
      | none => rw [hw] at h1; cases h1
      | some w =>
        rw [hw] at h1
        simp only [Bool.and_eq_true, beq_iff_eq, Option.isNone_iff_eq_none] at h1
        obtain ⟨⟨⟨hlo, hg⟩, himg⟩, hport⟩ := h1
        have heq := hW _ (PortMapW.img_mem himg)
        simp only [obsOf, List.getD_eq_getElem?_getD, List.getElem?_map, hw, Option.map_some,
          Option.getD_some]
        rw [heq]
        obtain ⟨port, lo, len, guard⟩ := w
        simp only at hlo hg hport ⊢
        subst hlo; subst hg
        cases port with
        | inp _ => simp at hport
        | out o nx =>
          cases nx with
          | true => simp at hport
          | false =>
            cases hb : (PortW.out o false).val (portsR DIp r0 insP n) with
            | none => simp [ObsW.val, hb]
            | some b =>
              have hwd : (DIp.outputs[o]?.map (·.width)) = some b.width := refOut_width (by
                simpa [PortW.val, portsR] using hb)
              have hlen : b.width = len := by
                have hport' : (DIp.outputs[o]?.map (·.width)) = some len := by simpa using hport
                rw [hwd] at hport'
                exact Option.some.inj hport'
              have hb' : PortW.val (portsR DIp r0 insP n) (PortW.out o) = some b := hb
              subst hlen
              rw [obsW_whole hb']
              simp
    | resp k =>
      simp only at h1
      cases hp : slp.resp[k]? with
      | none => rw [hp] at h1; cases h1
      | some pp =>
        rw [hp] at h1
        simp only [beq_iff_eq] at h1
        have heq := hW _ (PortMapW.img_mem h1)
        simp only [respOf, portVals, List.getD_eq_getElem?_getD, List.getElem?_map, hp,
          Option.map_some, Option.getD_some]
        rw [heq]
    | gated g a b =>
      simp only at h1
      cases hwg : slp.obs[g]? with
      | none => rw [hwg] at h1; cases h1
      | some wg =>
      cases hwa : slp.obs[a]? with
      | none => rw [hwg, hwa] at h1; cases h1
      | some wa =>
      cases hp : slp.resp[b]? with
      | none => rw [hwg, hwa, hp] at h1; cases h1
      | some pp =>
      rw [hwg, hwa, hp] at h1
      simp only [Bool.and_eq_true, beq_iff_eq, Option.isNone_iff_eq_none] at h1
      obtain ⟨⟨⟨⟨⟨⟨⟨himg, hglo⟩, hglen⟩, hgg⟩, halo⟩, haport⟩, haguard⟩, hpw⟩ := h1
      have heq := hW _ (PortMapW.img_mem himg)
      have hr : (respOf (portsR DIp r0 insP n) slp).getD b 0
          = ((pp.val (portsR DIp r0 insP n)).map bv_uint).getD 0 := by
        simp only [respOf, portVals, List.getD_eq_getElem?_getD, List.getElem?_map, hp,
          Option.map_some, Option.getD_some]
      have hoa : (obsOf (portsR DIp r0 insP n) slp).getD a 0 = (wa.val (portsR DIp r0 insP n)).getD 0 := by
        simp only [obsOf, List.getD_eq_getElem?_getD, List.getElem?_map, hwa, Option.map_some,
          Option.getD_some]
      have hog : (obsOf (portsR DIp r0 insP n) slp).getD g 0 = (wg.val (portsR DIp r0 insP n)).getD 0 := by
        simp only [obsOf, List.getD_eq_getElem?_getD, List.getElem?_map, hwg, Option.map_some,
          Option.getD_some]
      show _ = (if (obsOf (portsR DIp r0 insP n) slp).getD g 0 ≠ 0 then (obsOf (portsR DIp r0 insP n) slp).getD a 0
        else (respOf (portsR DIp r0 insP n) slp).getD b 0)
      rw [hr, hoa, hog, heq]
      split
      · rename_i hne
        obtain ⟨gport, glo, glen, gguard⟩ := wg
        obtain ⟨aport, alo, alen, aguard⟩ := wa
        simp only at hglo hglen hgg halo haport haguard hne ⊢
        subst hglo; subst hglen; subst hgg; subst halo; subst aport; subst haguard
        cases pp with
        | inp _ => simp at hpw
        | out o nx =>
          cases nx with
          | true => simp at hpw
          | false =>
            cases hb : (PortW.out o false).val (portsR DIp r0 insP n) with
            | none => simp [ObsW.val, hb]
            | some b' =>
              cases hgb : gport.val (portsR DIp r0 insP n) with
              | none => simp [ObsW.val, hgb] at hne
              | some gb =>
                have hbit : (BV.bits gb).getLsbD 0 = true := by
                  simp only [ObsW.val, hgb, Option.bind_eq_bind, Option.bind_some, sliceBits,
                    Option.pure_def, Option.getD_some] at hne
                  simp only [BitVec.getLsbD, Nat.testBit, Nat.shiftRight_zero, Nat.one_and_eq_mod_two]
                  have : ((BV.bits gb).extractLsb' 0 1).toNat ≠ 0 := by exact_mod_cast hne
                  rw [BitVec.extractLsb'_toNat, Nat.shiftRight_zero, Nat.pow_one] at this
                  simp only [bne_iff_ne, ne_eq]
                  omega
                have hwd : (DIp.outputs[o]?.map (·.width)) = some b'.width := refOut_width (by
                  simpa [PortW.val, portsR] using hb)
                have hlen : b'.width = alen := by
                  have hpw' : (DIp.outputs[o]?.map (·.width)) = some alen := by simpa using hpw
                  rw [hwd] at hpw'
                  exact Option.some.inj hpw'
                subst hlen
                have hwhole := obsW_whole (C := portsR DIp r0 insP n) (p := PortW.out o false) hb
                simp only [ObsW.val, hb, Option.bind_eq_bind, Option.bind_some, Option.pure_def,
                  Option.some.injEq] at hwhole
                simp only [ObsW.val, hb, hgb, Option.bind_eq_bind, Option.bind_some, sliceBits, hbit,
                  if_true, Option.pure_def, Option.map_some, Option.getD_some]
                simp only [sliceBits] at hwhole
                rw [hwhole]
      · rfl
  | [], _ :: _, h => by simp [wordsOK] at h
  | _ :: _, [], h => by simp [wordsOK] at h

/-- **A checked wire**: under the wiring's port equalities, the two slots fire together and the
consumer's response words are `wireF srcs` of the producer's. -/
theorem wireCk_sound {DIp : DesignCert} {r0 : RuntimeState} {insP : Nat → RuntimeInput} {n : Nat}
    {W : PortMapW} {CC : Ports} (hW : ∀ pq ∈ W, pq.2.val CC = pq.1.val (portsR DIp r0 insP n))
    {slp slc : SlotS} {srcs : List WSrc} (h : wireCk DIp W slp slc srcs = true) :
    slc.kind.bit CC = slp.kind.bit (portsR DIp r0 insP n)
    ∧ respOf CC slc = wireF srcs (obsOf (portsR DIp r0 insP n) slp) (respOf (portsR DIp r0 insP n) slp) := by
  simp only [wireCk, Bool.and_eq_true] at h
  exact ⟨BitE.renEq_bit hW _ _ h.1, wordsOK_sound hW _ _ h.2⟩

end HDLProof.Check
