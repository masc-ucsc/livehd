import HDLProof.Theory.Wire

/-!
# The wired product of N channel specs, and circular assume-guarantee over N components

`Theory.Wire` joins two specs by wires. This file joins any number of components (indexed by
`Nat`), each a channel spec of one type, by a table of product channels (`PDesc`):
- `solo i c`: component `i`'s channel `c`, alone; its response comes from the environment;
- `wire i c j d f`: component `i`'s channel `c` presents a word `o` and receives the environment's
  response `r`; component `j`'s channel `d` takes `f o r` as its response (`i ≠ j`). The word may
  carry what the producer presents (a request's fields) and what it receives (data that the
  producer passes through, such as a free read value).

`Spec.prodN`: the product spec over the components' states (`Nat → S`). `projN i`: a list of
product events read as component `i`'s events. `prodN_run`: a product list whose projections are
valid runs of the components is a valid product run, ending in the components' end states.
`Exec.prodN_refines`: a product run whose cycles project onto N refining runs refines the product.
`ag_inductionN`: N components, each guaranteeing at cycle `n` from its own assumptions before `n`,
each assumption at `n` following from the guarantees at `n` and the environment: every assumption
holds at every cycle.

Pure Lean (no Mathlib, no hardware). The certificate instance is `Check.RefMapWireN`.
-/

namespace HDLProof.Theory

variable {S C O R : Type}

/-- A product channel: a component's channel alone, or a wire between two components. -/
inductive PDesc (C O R : Type) where
  | solo (i : Nat) (c : C)
  | wire (i : Nat) (c : C) (j : Nat) (d : C) (f : O → R → R)

/-- Component `i`'s state replaced by `x`. -/
def upd (σ : Nat → S) (i : Nat) (x : S) : Nat → S := fun k => if k = i then x else σ k

theorem upd_same (σ : Nat → S) (i : Nat) (x : S) : upd σ i x i = x := by simp [upd]

theorem upd_ne (σ : Nat → S) {i k : Nat} (x : S) (h : k ≠ i) : upd σ i x k = σ k := by simp [upd, h]

/-- **The wired product of N channel specs.** -/
def Spec.prodN [Inhabited O] (sps : Nat → Spec S C O R) (pd : Nat → Option (PDesc C O R)) :
    Spec (Nat → S) Nat O R where
  en σ k := match pd k with
    | some (.solo i c) => (sps i).en (σ i) c
    | some (.wire i c j d _) => (sps i).en (σ i) c && (sps j).en (σ j) d
    | none => false
  out σ k := match pd k with
    | some (.solo i c) => (sps i).out (σ i) c
    | some (.wire i c _ _ _) => (sps i).out (σ i) c
    | none => default
  δ σ k r := match pd k with
    | some (.solo i c) => upd σ i ((sps i).δ (σ i) c r)
    | some (.wire i c j d f) =>
        upd (upd σ i ((sps i).δ (σ i) c r)) j ((sps j).δ (σ j) d (f ((sps i).out (σ i) c) r))
    | none => σ

section
variable [Inhabited O] (sps : Nat → Spec S C O R) (pd : Nat → Option (PDesc C O R))

/-- **Component `i`'s events** in a list of product events, from a product state. -/
def projN (i : Nat) : (Nat → S) → List (Ev Nat R) → List (Ev C R)
  | _, [] => []
  | σ, (k, r) :: u =>
    let rest := projN i ((Spec.prodN sps pd).δ σ k r) u
    match pd k with
    | some (.solo i' c) => if i' = i then (c, r) :: rest else rest
    | some (.wire i' c j d f) =>
        if i' = i then (c, r) :: rest
        else if j = i then (d, f ((sps i').out (σ i') c) r) :: rest
        else rest
    | none => rest

/-- Every product channel is described, and every wire joins two different components. -/
def WellFormed : Prop :=
  ∀ k i c j d f, pd k = some (.wire i c j d f) → i ≠ j

/-- **A product list whose projections are valid runs is a valid product run**, and it ends in the
components' end states. -/
theorem prodN_run (hwf : WellFormed pd) :
    ∀ (u : List (Ev Nat R)) (σ : Nat → S), (∀ e ∈ u, (pd e.1).isSome) →
      (∀ i, (sps i).Valid (σ i) (projN sps pd i σ u)) →
      (Spec.prodN sps pd).Valid σ u ∧
        ∀ i, (Spec.prodN sps pd).run σ u i = (sps i).run (σ i) (projN sps pd i σ u)
  | [], _, _, _ => ⟨trivial, fun _ => rfl⟩
  | (k, r) :: u, σ, hdef, hv => by
    have hk : (pd k).isSome := hdef (k, r) (List.mem_cons_self ..)
    have hdef' : ∀ e ∈ u, (pd e.1).isSome := fun e he => hdef e (List.mem_cons_of_mem _ he)
    cases hp : pd k with
    | none => rw [hp] at hk; cases hk
    | some p =>
      cases p with
      | solo i0 c =>
        -- component i0 steps, the others keep their state
        have hv0 := hv i0
        simp only [projN, hp, if_true] at hv0
        obtain ⟨hen, hv0'⟩ := hv0
        have hrest : ∀ i, (sps i).Valid (((Spec.prodN sps pd).δ σ k r) i)
            (projN sps pd i ((Spec.prodN sps pd).δ σ k r) u) := by
          intro i
          by_cases hi : i = i0
          · subst hi
            have : ((Spec.prodN sps pd).δ σ k r) i = (sps i).δ (σ i) c r := by
              simp [Spec.prodN, hp, upd_same]
            rw [this]; exact hv0'
          · have := hv i
            simp only [projN, hp, show i0 ≠ i from fun e => hi e.symm, if_false] at this
            have h2 : ((Spec.prodN sps pd).δ σ k r) i = σ i := by
              simp [Spec.prodN, hp, upd_ne _ _ hi]
            rw [h2]; exact this
        obtain ⟨ih1, ih2⟩ := prodN_run hwf u _ hdef' hrest
        refine ⟨⟨by simp [Spec.prodN, hp, hen], ih1⟩, fun i => ?_⟩
        rw [show (Spec.prodN sps pd).run σ ((k, r) :: u) = (Spec.prodN sps pd).run
          ((Spec.prodN sps pd).δ σ k r) u from rfl, ih2 i]
        by_cases hi : i = i0
        · subst hi
          simp [projN, hp, Spec.run, Spec.prodN, upd_same]
        · simp only [projN, hp, show i0 ≠ i from fun e => hi e.symm, if_false]
          simp [Spec.prodN, hp, upd_ne _ _ hi]
      | wire i0 c j0 d f =>
        have hij : i0 ≠ j0 := hwf k i0 c j0 d f hp
        have hji : j0 ≠ i0 := fun e => hij e.symm
        have hvi := hv i0
        simp only [projN, hp, if_true] at hvi
        obtain ⟨heni, hvi'⟩ := hvi
        have hvj := hv j0
        simp only [projN, hp, hij, if_false, if_true] at hvj
        obtain ⟨henj, hvj'⟩ := hvj
        have hrest : ∀ i, (sps i).Valid (((Spec.prodN sps pd).δ σ k r) i)
            (projN sps pd i ((Spec.prodN sps pd).δ σ k r) u) := by
          intro i
          by_cases hi : i = i0
          · subst hi
            have : ((Spec.prodN sps pd).δ σ k r) i = (sps i).δ (σ i) c r := by
              simp [Spec.prodN, hp, upd_same, upd_ne _ _ hij]
            rw [this]; exact hvi'
          · by_cases hj : i = j0
            · subst hj
              have : ((Spec.prodN sps pd).δ σ k r) i
                  = (sps i).δ (σ i) d (f ((sps i0).out (σ i0) c) r) := by
                simp [Spec.prodN, hp, upd_same]
              rw [this]; exact hvj'
            · have := hv i
              simp only [projN, hp, show i0 ≠ i from fun e => hi e.symm,
                show j0 ≠ i from fun e => hj e.symm, if_false] at this
              have h2 : ((Spec.prodN sps pd).δ σ k r) i = σ i := by
                simp [Spec.prodN, hp, upd_ne _ _ hi, upd_ne _ _ hj]
              rw [h2]; exact this
        obtain ⟨ih1, ih2⟩ := prodN_run hwf u _ hdef' hrest
        refine ⟨⟨by simp [Spec.prodN, hp, heni, henj], ih1⟩, fun i => ?_⟩
        rw [show (Spec.prodN sps pd).run σ ((k, r) :: u) = (Spec.prodN sps pd).run
          ((Spec.prodN sps pd).δ σ k r) u from rfl, ih2 i]
        by_cases hi : i = i0
        · subst hi
          simp [projN, hp, Spec.run, Spec.prodN, upd_same, upd_ne _ _ hij]
        · by_cases hj : i = j0
          · subst hj
            simp only [projN, hp, hij, if_false, if_true, Spec.run]
            simp [Spec.prodN, hp, upd_same]
          · simp only [projN, hp, show i0 ≠ i from fun e => hi e.symm,
              show j0 ≠ i from fun e => hj e.symm, if_false]
            simp [Spec.prodN, hp, upd_ne _ _ hi, upd_ne _ _ hj]

end

/-- **The wired product of N runs.** A product run whose architectural state is the components'
states and whose every cycle's events project onto the components' events of that cycle refines
the product spec, when each component's run refines its own spec. -/
theorem Exec.prodN_refines [Inhabited O] {sps : Nat → Spec S C O R} {pd : Nat → Option (PDesc C O R)}
    (hwf : WellFormed pd) {XS : Nat → Exec S C R} {X : Exec (Nat → S) Nat R}
    (hX : ∀ i, (XS i).Refines (sps i)) (hR : ∀ i, (XS i).R0 = X.R0)
    (harch : ∀ n, X.R0 ≤ n → ∀ i, X.arch n i = (XS i).arch n)
    (hdef : ∀ n, X.R0 ≤ n → ∀ e ∈ X.evs n, (pd e.1).isSome)
    (hproj : ∀ n, X.R0 ≤ n → ∀ i, projN sps pd i (X.arch n) (X.evs n) = (XS i).evs n) :
    X.Refines (Spec.prodN sps pd) := by
  intro n hn
  have key := prodN_run sps pd hwf (X.evs n) (X.arch n) (hdef n hn)
    (fun i => by rw [hproj n hn i, harch n hn i]; exact ((hX i) n (by rw [hR i]; exact hn)).1)
  refine ⟨key.1, ?_⟩
  funext i
  rw [key.2 i, hproj n hn i, harch n hn i, harch (n + 1) (by omega) i]
  exact ((hX i) n (by rw [hR i]; exact hn)).2

/-! ## Circular assume-guarantee over N components -/

/-- **Assume-guarantee over N components, with assumptions up to cycle `n-1`.** Component `i`
guarantees `G i n` whenever its assumptions held at every cycle before `n`; its assumption at `n`
follows from every component's guarantee at `n` and the environment's `E i n`. If the environment
keeps `E` at every cycle, every assumption holds at every cycle. -/
theorem ag_inductionN {Asm G E : Nat → Nat → Prop}
    (hg : ∀ i n, (∀ j, j < n → Asm i j) → G i n)
    (hw : ∀ i n, (∀ i', G i' n) → E i n → Asm i n)
    (hE : ∀ i n, E i n) : ∀ i n, Asm i n := by
  have key : ∀ n, ∀ j, j < n → ∀ i, Asm i j := by
    intro n
    induction n with
    | zero => intro j hj; omega
    | succ n ih =>
      intro j hj i
      rcases Nat.lt_or_ge j n with h | h
      · exact ih j h i
      · have hjn : j = n := by omega
        subst hjn
        exact hw i j (fun i' => hg i' j (fun k hk => ih k hk i')) (hE i j)
  exact fun i n => key (n + 1) n (Nat.lt_succ_self n) i

end HDLProof.Theory
