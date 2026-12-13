import HDLProof.Theory.OutOK

/-!
# Guarded refinement with outputs, and hiding internal events

Two pieces a system theorem over wired components needs: the end-spec link and hiding internal events.

**Guarded refinement (`SpecRefinesOG`).** `SpecRefinesO` (`OutOK`) asks every allowed `sp1` event to map
to allowed `sp2` events. A product of component specs allows events the environment never makes (a
request to an address outside the map, when the masters only use mapped addresses). `SpecRefinesOG`
asks the same only of the events a guard `G c r` admits: `G` reads the event's channel and response,
never the state, so it is an assumption about the environment's answers. `Exec.mapG_refines`: a run
refining `sp1`, all of whose events satisfy `G`, refines `sp2` through the map, and
`Exec.mapG_annot`: the mapped run presents, event by event, what `ob` says of the run's events.

**Hiding (`Spec.HTrace`).** An end spec may have internal events (the linearization of a read beat
inside the memory). `hideA vis` keeps the events of the channels `vis` accepts; `Spec.HTrace sp vis s t`
says `t` is what a valid run of `sp` from `s` shows once its internal events are hidden.
`Exec.mapG_htrace`: up to every cycle, the mapped run's visible events form such a trace of `sp2`.

Pure Lean (no Mathlib, no hardware). The certificate instance is `Check.ProdRef`.
-/

namespace HDLProof.Theory

variable {S₁ C₁ O₁ R₁ S₂ C₂ O₂ R₂ : Type}

/-- **A guarded spec refinement with outputs.** For every `sp1` event allowed in a state where `P1`
holds and admitted by the guard `G`: its `sp2` events (`dec`) are allowed from `π`'s state, take it to
`π` of the next state, and present what `ob` says of the event's channel, word and response; and `P1`
is kept. -/
structure SpecRefinesOG (sp1 : Spec S₁ C₁ O₁ R₁) (sp2 : Spec S₂ C₂ O₂ R₂) (P1 : S₁ → Prop)
    (G : C₁ → R₁ → Prop) where
  π     : S₁ → S₂
  dec   : S₁ → Ev C₁ R₁ → List (Ev C₂ R₂)
  ob    : C₁ → O₁ → R₁ → List (C₂ × (O₂ × R₂))
  pres  : ∀ s c r, P1 s → sp1.en s c = true → G c r → P1 (sp1.δ s c r)
  step  : ∀ s c r, P1 s → sp1.en s c = true → G c r →
    sp2.Valid (π s) (dec s (c, r)) ∧ π (sp1.δ s c r) = sp2.run (π s) (dec s (c, r))
  outOK : ∀ s c r, P1 s → sp1.en s c = true → G c r →
    sp2.annot (π s) (dec s (c, r)) = ob c (sp1.out s c) r

namespace SpecRefinesOG

variable {sp1 : Spec S₁ C₁ O₁ R₁} {sp2 : Spec S₂ C₂ O₂ R₂} {P1 : S₁ → Prop} {G : C₁ → R₁ → Prop}
  (h : SpecRefinesOG sp1 sp2 P1 G)

/-- The `sp2` events of a list of `sp1` events. -/
def decList : S₁ → List (Ev C₁ R₁) → List (Ev C₂ R₂)
  | _, [] => []
  | s, (c, r) :: u => h.dec s (c, r) ++ decList (sp1.δ s c r) u

/-- Along a valid `sp1` run of admitted events: `P1` is kept, the `sp2` events are a valid run from
`π`'s state ending in `π` of the end state, and they present `ob` of the `sp1` events. -/
theorem run_map : ∀ (u : List (Ev C₁ R₁)) (s : S₁), P1 s → sp1.Valid s u → (∀ e ∈ u, G e.1 e.2) →
    P1 (sp1.run s u) ∧ sp2.Valid (h.π s) (h.decList s u) ∧ h.π (sp1.run s u) = sp2.run (h.π s) (h.decList s u)
    ∧ sp2.annot (h.π s) (h.decList s u) = (sp1.annot s u).flatMap fun e => h.ob e.1 e.2.1 e.2.2
  | [], _, hP, _, _ => ⟨hP, trivial, rfl, rfl⟩
  | (c, r) :: u, s, hP, ⟨he, hv⟩, hG => by
    have hg : G c r := hG (c, r) (List.mem_cons_self ..)
    have hG' : ∀ e ∈ u, G e.1 e.2 := fun e he' => hG e (List.mem_cons_of_mem _ he')
    obtain ⟨hv1, hr1⟩ := h.step s c r hP he hg
    have hP1 := h.pres s c r hP he hg
    obtain ⟨ihP, ihv, ihr, iha⟩ := run_map u _ hP1 hv hG'
    refine ⟨ihP, Spec.valid_append.mpr ⟨hv1, ?_⟩, ?_, ?_⟩
    · rw [← hr1]; exact ihv
    · simp only [decList, Spec.run, Spec.run_append]; rw [ihr, hr1]
    · simp only [decList, Spec.annot, List.flatMap_cons]
      rw [Spec.annot_append, h.outOK s c r hP he hg, ← hr1, iha]

end SpecRefinesOG

/-- The run seen through a guarded refinement. -/
def Exec.mapG {sp1 : Spec S₁ C₁ O₁ R₁} {sp2 : Spec S₂ C₂ O₂ R₂} {P1 : S₁ → Prop}
    {G : C₁ → R₁ → Prop} (h : SpecRefinesOG sp1 sp2 P1 G) (X : Exec S₁ C₁ R₁) : Exec S₂ C₂ R₂ where
  R0 := X.R0
  arch := fun n => h.π (X.arch n)
  evs := fun n => h.decList (X.arch n) (X.evs n)

/-- Every event of the run from `R0` on is admitted by the guard. -/
def Exec.Admitted (X : Exec S₁ C₁ R₁) (G : C₁ → R₁ → Prop) : Prop :=
  ∀ n, X.R0 ≤ n → ∀ e ∈ X.evs n, G e.1 e.2

section
variable {sp1 : Spec S₁ C₁ O₁ R₁} {sp2 : Spec S₂ C₂ O₂ R₂} {P1 : S₁ → Prop} {G : C₁ → R₁ → Prop}
  {X : Exec S₁ C₁ R₁}

/-- `P1` holds at every cycle from `R0` on. -/
theorem Exec.presG (h : SpecRefinesOG sp1 sp2 P1 G) (hX : X.Refines sp1) (hP : P1 (X.arch X.R0)) (hG : X.Admitted G) :
    ∀ n, X.R0 ≤ n → P1 (X.arch n) := by
  intro n hn
  obtain ⟨k, rfl⟩ : ∃ k, n = X.R0 + k := ⟨n - X.R0, by omega⟩
  induction k with
  | zero => simpa using hP
  | succ k ih =>
    have hk := ih (Nat.le_add_right _ _)
    obtain ⟨hv, hr⟩ := hX (X.R0 + k) (Nat.le_add_right _ _)
    rw [show X.R0 + (k + 1) = X.R0 + k + 1 by omega, hr]
    exact (h.run_map _ _ hk hv (hG _ (Nat.le_add_right _ _))).1

/-- **A guarded refinement maps an admitted run.** A run refining `sp1` from a state where `P1` holds,
all of whose events the guard admits, refines `sp2` through the map. -/
theorem Exec.mapG_refines (h : SpecRefinesOG sp1 sp2 P1 G) (hX : X.Refines sp1) (hP : P1 (X.arch X.R0)) (hG : X.Admitted G) :
    (Exec.mapG h X).Refines sp2 := by
  intro n hn
  obtain ⟨hv, hr⟩ := hX n hn
  have := h.run_map (X.evs n) (X.arch n) (Exec.presG h hX hP hG n hn) hv (hG n hn)
  refine ⟨this.2.1, ?_⟩
  show h.π (X.arch (n + 1)) = _
  rw [hr]; exact this.2.2.1

/-- **What the mapped run presents.** In every cycle from `R0` on, the mapped run's events present
`ob` of the run's events. -/
theorem Exec.mapG_annot (h : SpecRefinesOG sp1 sp2 P1 G) (hX : X.Refines sp1) (hP : P1 (X.arch X.R0)) (hG : X.Admitted G) :
    ∀ n, X.R0 ≤ n → sp2.annot ((Exec.mapG h X).arch n) ((Exec.mapG h X).evs n)
      = (sp1.annot (X.arch n) (X.evs n)).flatMap fun e => h.ob e.1 e.2.1 e.2.2 := by
  intro n hn
  exact (h.run_map (X.evs n) (X.arch n) (Exec.presG h hX hP hG n hn) (hX n hn).1 (hG n hn)).2.2.2

/-- The mapped run's events up to cycle `n` present `ob` of the run's events up to `n`. -/
theorem Exec.mapG_annot_upTo (h : SpecRefinesOG sp1 sp2 P1 G) (hX : X.Refines sp1) (hP : P1 (X.arch X.R0)) (hG : X.Admitted G) :
    ∀ n, sp2.annot ((Exec.mapG h X).arch X.R0) ((Exec.mapG h X).upTo n)
      = (sp1.annot (X.arch X.R0) (X.upTo n)).flatMap fun e => h.ob e.1 e.2.1 e.2.2 := by
  have hXm := Exec.mapG_refines h hX hP hG
  intro n
  induction n with
  | zero => rfl
  | succ n ih =>
    simp only [Exec.upTo, Spec.annot_append, List.flatMap_append]
    rw [ih]
    congr 1
    by_cases hn : X.R0 ≤ n
    · have hn' : (Exec.mapG h X).R0 ≤ n := hn
      simp only [hn, hn', if_true]
      have hr := (Exec.upTo_valid hXm (n - X.R0)).2
      have hr1 := (Exec.upTo_valid hX (n - X.R0)).2
      rw [show (Exec.mapG h X).R0 + (n - X.R0) = n by show X.R0 + (n - X.R0) = n; omega] at hr
      rw [show X.R0 + (n - X.R0) = n by omega] at hr1
      have hstart : (Exec.mapG h X).arch (Exec.mapG h X).R0 = (Exec.mapG h X).arch X.R0 := rfl
      rw [← hstart, hr, hr1]
      exact Exec.mapG_annot h hX hP hG n hn
    · have hn' : ¬ (Exec.mapG h X).R0 ≤ n := hn
      simp [hn, hn', Spec.annot]

end

/-! ## Hiding -/

/-- The events of the channels `vis` accepts. -/
def hideA {C O R : Type} (vis : C → Bool) (l : List (C × (O × R))) : List (C × (O × R)) :=
  l.filter fun e => vis e.1

/-- `t` is what a valid run of `sp` from `s` shows once the events of the channels `vis` rejects are
hidden. -/
def Spec.HTrace {S C O R : Type} (sp : Spec S C O R) (vis : C → Bool) (s : S) (t : List (C × (O × R))) :
    Prop :=
  ∃ u, sp.Valid s u ∧ hideA vis (sp.annot s u) = t

theorem hideA_flatMap {C O R α : Type} (vis : C → Bool) (f : α → List (C × (O × R))) (l : List α) :
    hideA vis (l.flatMap f) = l.flatMap fun a => hideA vis (f a) := by
  induction l with
  | nil => rfl
  | cons a l ih => simp only [hideA] at ih ⊢; simp [List.filter_append, ih]

/-- **The visible trace of a guarded refinement.** Up to every cycle, the run's events, mapped by
`ob` and with the channels `vis` rejects hidden, are a hidden trace of `sp2` from `π` of the run's
start. -/
theorem Exec.mapG_htrace {sp1 : Spec S₁ C₁ O₁ R₁} {sp2 : Spec S₂ C₂ O₂ R₂} {P1 : S₁ → Prop}
    {G : C₁ → R₁ → Prop} (h : SpecRefinesOG sp1 sp2 P1 G) {X : Exec S₁ C₁ R₁}
    (hX : X.Refines sp1) (hP : P1 (X.arch X.R0)) (hG : X.Admitted G) (vis : C₂ → Bool) (n : Nat) :
    sp2.HTrace vis (h.π (X.arch X.R0))
      ((sp1.annot (X.arch X.R0) (X.upTo n)).flatMap fun e => hideA vis (h.ob e.1 e.2.1 e.2.2)) := by
  have hXm := Exec.mapG_refines h hX hP hG
  refine ⟨(Exec.mapG h X).upTo n, Exec.upTo_valid' hXm n, ?_⟩
  have := Exec.mapG_annot_upTo h hX hP hG n
  show hideA vis (sp2.annot ((Exec.mapG h X).arch X.R0) ((Exec.mapG h X).upTo n)) = _
  rw [this, hideA_flatMap]

end HDLProof.Theory
