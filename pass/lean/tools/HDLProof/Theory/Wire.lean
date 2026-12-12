import HDLProof.Theory.Compose

/-!
# Wired products: two refining runs, wired at channel boundaries, refine the wired product of their specs

Theory extension 2 of the AXI automated-abstraction plan. Two components A and B refine their own
channel specs `spA` and `spB`. A **wiring** joins some of A's channels to some of B's: on wire `k`
from A to B, A's channel `aOut k` presents a word and B's channel `bIn k` takes it as its response
(through `ab k`, a translation of words); wires from B to A are the mirror image. The **wired
product** `Spec.wire spA spB wi` is a channel spec over the pair of states:
- a channel of A or of B that no wire uses steps that component alone (`a c`, `b c`);
- a wire is ONE event (`ab k`, `ba k`): it is allowed when both ends are, the producer steps with its
  own response, and the consumer steps with the producer's presented word as its response. The
  wire's word is internal: the product presents it, and no environment answers it.

**Projection** (`proj`): a list of product events, from a product state, read as A's events and B's
events. A wire event becomes one event on each side, the consumer's response being the word the
producer presents at that point.

**`wire_run`**: if A's projection is a valid run of `spA` and B's of `spB`, the product list is a
valid run of the product and ends in the pair of the two end states. **`Exec.wire_refines`**: a
product run whose cycles project onto two refining runs refines the product spec. This is what a
hardware statement uses: each component's cycle events come from its own refinement-map check, and
the product's cycle events are their merge in a common order (the slot order condition).

**`ag_induction`**: circular assume-guarantee over cycles. Each component guarantees, at cycle `n`,
what it promises its neighbour, provided its own assumptions held at every EARLIER cycle (the
"assume up to cycle n-1" form, which Moore boundaries give: a registered output at `n` depends only
on the inputs before `n`). Each component's assumption at `n` follows from its neighbour's guarantee
at `n` and the outer environment's assumption at `n`. Then every assumption holds at every cycle.
Liveness (justice) is not composed here.

Pure Lean (no Mathlib, no hardware). The certificate instance is `Check.RefMapWire`.
-/

namespace HDLProof.Theory

variable {SA CA OA RA SB CB OB RB WAB WBA : Type}

/-- A wiring of spec A to spec B. Wire `k : WAB` carries A's channel `aOut k`'s presented word to B's
channel `bIn k` as its response, translated by `ab k`; wire `k : WBA` carries B's channel `bOut k`'s
word to A's channel `aIn k`, translated by `ba k`. -/
structure Wiring (CA OA RA CB OB RB WAB WBA : Type) where
  aOut : WAB → CA
  bIn  : WAB → CB
  ab   : WAB → OA → RB
  bOut : WBA → CB
  aIn  : WBA → CA
  ba   : WBA → OB → RA

/-- The wired product's channels: one of A's or B's alone, or a wire. -/
inductive PCh (CA CB WAB WBA : Type) where
  | a (c : CA)
  | b (c : CB)
  | ab (k : WAB)
  | ba (k : WBA)
  deriving DecidableEq

/-- **The wired product of two channel specs.** A product event receives a pair of responses; a
channel of A reads the first, a channel of B the second, a wire its producer's. It presents what the
component (or the wire's producer) presents. -/
def Spec.wire (spA : Spec SA CA OA RA) (spB : Spec SB CB OB RB)
    (wi : Wiring CA OA RA CB OB RB WAB WBA) :
    Spec (SA × SB) (PCh CA CB WAB WBA) (Option OA × Option OB) (RA × RB) where
  en s c := match c with
    | .a c => spA.en s.1 c
    | .b c => spB.en s.2 c
    | .ab k => spA.en s.1 (wi.aOut k) && spB.en s.2 (wi.bIn k)
    | .ba k => spB.en s.2 (wi.bOut k) && spA.en s.1 (wi.aIn k)
  out s c := match c with
    | .a c => (some (spA.out s.1 c), none)
    | .b c => (none, some (spB.out s.2 c))
    | .ab k => (some (spA.out s.1 (wi.aOut k)), none)
    | .ba k => (none, some (spB.out s.2 (wi.bOut k)))
  δ s c r := match c with
    | .a c => (spA.δ s.1 c r.1, s.2)
    | .b c => (s.1, spB.δ s.2 c r.2)
    | .ab k => (spA.δ s.1 (wi.aOut k) r.1, spB.δ s.2 (wi.bIn k) (wi.ab k (spA.out s.1 (wi.aOut k))))
    | .ba k => (spA.δ s.1 (wi.aIn k) (wi.ba k (spB.out s.2 (wi.bOut k))), spB.δ s.2 (wi.bOut k) r.2)

section
variable (spA : Spec SA CA OA RA) (spB : Spec SB CB OB RB) (wi : Wiring CA OA RA CB OB RB WAB WBA)

/-- **The projection of product events** onto A's events and B's events, from a product state. A
wire event is one event on each side; the consumer's response is the producer's presented word,
translated. -/
def proj : SA × SB → List (Ev (PCh CA CB WAB WBA) (RA × RB)) → List (Ev CA RA) × List (Ev CB RB)
  | _, [] => ([], [])
  | s, (c, r) :: u =>
    let t := proj ((Spec.wire spA spB wi).δ s c r) u
    match c with
    | .a c => ((c, r.1) :: t.1, t.2)
    | .b c => (t.1, (c, r.2) :: t.2)
    | .ab k => ((wi.aOut k, r.1) :: t.1, (wi.bIn k, wi.ab k (spA.out s.1 (wi.aOut k))) :: t.2)
    | .ba k => ((wi.aIn k, wi.ba k (spB.out s.2 (wi.bOut k))) :: t.1, (wi.bOut k, r.2) :: t.2)

/-- **A product list whose projections are valid runs is a valid run of the product**, and it ends
in the pair of the two components' end states. -/
theorem wire_run : ∀ (u : List (Ev (PCh CA CB WAB WBA) (RA × RB))) (s : SA × SB),
    spA.Valid s.1 (proj spA spB wi s u).1 → spB.Valid s.2 (proj spA spB wi s u).2 →
    (Spec.wire spA spB wi).Valid s u ∧
      (Spec.wire spA spB wi).run s u = (spA.run s.1 (proj spA spB wi s u).1, spB.run s.2 (proj spA spB wi s u).2)
  | [], _, _, _ => ⟨trivial, rfl⟩
  | (c, r) :: u, s, hA, hB => by
    cases c with
    | a c =>
      obtain ⟨hen, hA'⟩ := hA
      obtain ⟨ih1, ih2⟩ := wire_run u ((Spec.wire spA spB wi).δ s (.a c) r) hA' hB
      exact ⟨⟨hen, ih1⟩, ih2⟩
    | b c =>
      obtain ⟨hen, hB'⟩ := hB
      obtain ⟨ih1, ih2⟩ := wire_run u ((Spec.wire spA spB wi).δ s (.b c) r) hA hB'
      exact ⟨⟨hen, ih1⟩, ih2⟩
    | ab k =>
      obtain ⟨henA, hA'⟩ := hA
      obtain ⟨henB, hB'⟩ := hB
      obtain ⟨ih1, ih2⟩ := wire_run u ((Spec.wire spA spB wi).δ s (.ab k) r) hA' hB'
      refine ⟨⟨?_, ih1⟩, ih2⟩
      show (spA.en s.1 (wi.aOut k) && spB.en s.2 (wi.bIn k)) = true
      rw [henA, henB]; rfl
    | ba k =>
      obtain ⟨henA, hA'⟩ := hA
      obtain ⟨henB, hB'⟩ := hB
      obtain ⟨ih1, ih2⟩ := wire_run u ((Spec.wire spA spB wi).δ s (.ba k) r) hA' hB'
      refine ⟨⟨?_, ih1⟩, ih2⟩
      show (spB.en s.2 (wi.bOut k) && spA.en s.1 (wi.aIn k)) = true
      rw [henA, henB]; rfl

/-- The projection of a concatenation, from the state the first part reaches. -/
theorem proj_append : ∀ (u v : List (Ev (PCh CA CB WAB WBA) (RA × RB))) (s : SA × SB),
    proj spA spB wi s (u ++ v)
      = ((proj spA spB wi s u).1 ++ (proj spA spB wi ((Spec.wire spA spB wi).run s u) v).1,
         (proj spA spB wi s u).2 ++ (proj spA spB wi ((Spec.wire spA spB wi).run s u) v).2)
  | [], _, _ => rfl
  | (c, r) :: u, v, s => by
    have ih := proj_append u v ((Spec.wire spA spB wi).δ s c r)
    cases c <;> simp only [List.cons_append, proj, ih, Spec.run, List.cons_append]

/-- A's events alone, as product events (B's response slot filled with `d`). -/
def liftA (d : RB) (es : List (Ev CA RA)) : List (Ev (PCh CA CB WAB WBA) (RA × RB)) :=
  es.map fun e => (.a e.1, (e.2, d))

/-- B's events alone, as product events (A's response slot filled with `d`). -/
def liftB (d : RA) (es : List (Ev CB RB)) : List (Ev (PCh CA CB WAB WBA) (RA × RB)) :=
  es.map fun e => (.b e.1, (d, e.2))

theorem proj_liftA (d : RB) : ∀ (es : List (Ev CA RA)) (s : SA × SB),
    proj spA spB wi s (liftA d es) = (es, []) ∧
      (Spec.wire spA spB wi).run s (liftA d es) = (spA.run s.1 es, s.2)
  | [], _ => ⟨rfl, rfl⟩
  | (c, r) :: es, s => by
    obtain ⟨h1, h2⟩ := proj_liftA d es (spA.δ s.1 c r, s.2)
    refine ⟨?_, h2⟩
    show ((c, r) :: (proj spA spB wi (spA.δ s.1 c r, s.2) (liftA d es)).1,
      (proj spA spB wi (spA.δ s.1 c r, s.2) (liftA d es)).2) = _
    rw [h1]

theorem proj_liftB (d : RA) : ∀ (es : List (Ev CB RB)) (s : SA × SB),
    proj spA spB wi s (liftB d es) = ([], es) ∧
      (Spec.wire spA spB wi).run s (liftB d es) = (s.1, spB.run s.2 es)
  | [], _ => ⟨rfl, rfl⟩
  | (c, r) :: es, s => by
    obtain ⟨h1, h2⟩ := proj_liftB d es (s.1, spB.δ s.2 c r)
    refine ⟨?_, h2⟩
    show ((proj spA spB wi (s.1, spB.δ s.2 c r) (liftB d es)).1,
      (c, r) :: (proj spA spB wi (s.1, spB.δ s.2 c r) (liftB d es)).2) = _
    rw [h1]

end

/-- **Wired product of runs.** A product run whose architectural state is the pair of two runs'
states and whose every cycle's events project onto the two runs' events of that cycle refines the
wired product of their specs, when each run refines its own spec. -/
theorem Exec.wire_refines {spA : Spec SA CA OA RA} {spB : Spec SB CB OB RB}
    {wi : Wiring CA OA RA CB OB RB WAB WBA} {XA : Exec SA CA RA} {XB : Exec SB CB RB}
    {X : Exec (SA × SB) (PCh CA CB WAB WBA) (RA × RB)}
    (hA : XA.Refines spA) (hB : XB.Refines spB) (hRA : XA.R0 = X.R0) (hRB : XB.R0 = X.R0)
    (harch : ∀ n, X.R0 ≤ n → X.arch n = (XA.arch n, XB.arch n))
    (hproj : ∀ n, X.R0 ≤ n → proj spA spB wi (X.arch n) (X.evs n) = (XA.evs n, XB.evs n)) :
    X.Refines (Spec.wire spA spB wi) := by
  intro n hn
  have hpA := hA n (by omega)
  have hpB := hB n (by omega)
  have hp := hproj n hn
  have ha := harch n hn
  have ha1 := harch (n + 1) (by omega)
  have key := wire_run spA spB wi (X.evs n) (X.arch n)
    (by rw [hp, ha]; exact hpA.1) (by rw [hp, ha]; exact hpB.1)
  refine ⟨key.1, ?_⟩
  rw [key.2, hp, ha1, ha, hpA.2, hpB.2]

/-- The cycle `n` events of a product run have, as A's side, exactly the events of `XA`'s cycle. -/
theorem Exec.wire_projA {spA : Spec SA CA OA RA} {spB : Spec SB CB OB RB}
    {wi : Wiring CA OA RA CB OB RB WAB WBA} {XA : Exec SA CA RA} {XB : Exec SB CB RB}
    {X : Exec (SA × SB) (PCh CA CB WAB WBA) (RA × RB)}
    (hproj : ∀ n, X.R0 ≤ n → proj spA spB wi (X.arch n) (X.evs n) = (XA.evs n, XB.evs n))
    (n : Nat) (hn : X.R0 ≤ n) : (proj spA spB wi (X.arch n) (X.evs n)).1 = XA.evs n := by
  rw [hproj n hn]

/-! ## Circular assume-guarantee over cycles -/

/-- **Assume-guarantee with assumptions up to cycle `n-1`.** Component A guarantees `GA n` whenever
its assumption held at every cycle before `n`; B likewise. A's assumption at `n` follows from B's
guarantee at `n` and the environment's `EA n`; B's from A's guarantee and `EB n`. If the environment
keeps `EA` and `EB` at every cycle, both assumptions hold at every cycle. -/
theorem ag_induction {AsmA AsmB GA GB EA EB : Nat → Prop}
    (hgA : ∀ n, (∀ j, j < n → AsmA j) → GA n) (hgB : ∀ n, (∀ j, j < n → AsmB j) → GB n)
    (hwA : ∀ n, GB n → EA n → AsmA n) (hwB : ∀ n, GA n → EB n → AsmB n)
    (hE : ∀ n, EA n ∧ EB n) : ∀ n, AsmA n ∧ AsmB n := by
  have key : ∀ n, ∀ j, j < n → AsmA j ∧ AsmB j := by
    intro n
    induction n with
    | zero => intro j hj; omega
    | succ n ih =>
      intro j hj
      rcases Nat.lt_or_ge j n with h | h
      · exact ih j h
      · have hjn : j = n := by omega
        subst hjn
        have gA := hgA j (fun i hi => (ih i hi).1)
        have gB := hgB j (fun i hi => (ih i hi).2)
        exact ⟨hwA j gB (hE j).1, hwB j gA (hE j).2⟩
  exact fun n => key (n + 1) n (Nat.lt_succ_self n)

/-- **The wired product, with circular assumptions.** Two runs that refine their specs whenever
their assumptions hold at every cycle, whose guarantees need only earlier assumptions, and whose
assumptions follow from the neighbour's guarantees and the environment, give a product run (merged
as `Exec.wire_refines` asks) that refines the wired product of the specs, under the environment's
assumptions alone. -/
theorem wired_refines {spA : Spec SA CA OA RA} {spB : Spec SB CB OB RB}
    {wi : Wiring CA OA RA CB OB RB WAB WBA} {XA : Exec SA CA RA} {XB : Exec SB CB RB}
    {X : Exec (SA × SB) (PCh CA CB WAB WBA) (RA × RB)} {AsmA AsmB GA GB EA EB : Nat → Prop}
    (hA : (∀ n, AsmA n) → XA.Refines spA) (hB : (∀ n, AsmB n) → XB.Refines spB)
    (hgA : ∀ n, (∀ j, j < n → AsmA j) → GA n) (hgB : ∀ n, (∀ j, j < n → AsmB j) → GB n)
    (hwA : ∀ n, GB n → EA n → AsmA n) (hwB : ∀ n, GA n → EB n → AsmB n)
    (hE : ∀ n, EA n ∧ EB n) (hRA : XA.R0 = X.R0) (hRB : XB.R0 = X.R0)
    (harch : ∀ n, X.R0 ≤ n → X.arch n = (XA.arch n, XB.arch n))
    (hproj : ∀ n, X.R0 ≤ n → proj spA spB wi (X.arch n) (X.evs n) = (XA.evs n, XB.evs n)) :
    X.Refines (Spec.wire spA spB wi) := by
  have hasm := ag_induction hgA hgB hwA hwB hE
  exact Exec.wire_refines (hA fun n => (hasm n).1) (hB fun n => (hasm n).2) hRA hRB harch hproj

end HDLProof.Theory
