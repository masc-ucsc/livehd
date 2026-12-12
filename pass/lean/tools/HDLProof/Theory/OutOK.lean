import HDLProof.Theory.Progress

/-!
# Spec refinement with outputs (`SpecRefinesO`, the `outOK` clause)

Theory extension 1 of the AXI automated-abstraction plan. `SpecRefines sp1 sp2 P1` (`Compose`) says
that each `sp1` event is a list of `sp2` events (`dec`) that is allowed and moves `π`'s state as the
`sp1` event moves its own. It says nothing about what those `sp2` events PRESENT, so a vertical chain
(RTL ⊑ L1 ⊑ L2 ⊑ spec) proved with it alone tells nothing about the words a master observes.

`SpecRefinesO` adds that clause, without changing `SpecRefines` or its users:
- `ob c o r`: what one `sp1` event on channel `c`, presenting `o` and receiving `r`, looks like at
  `sp2`: its `sp2` events, each with the word it presents and the response it receives. It reads
  only the event's channel, word and response, never `sp1`'s hidden state;
- `outOK`: in every state where `P1` holds and the event is allowed, the `sp2` events that `dec`
  gives, annotated from `π`'s state, are exactly `ob c (sp1.out s c) r`.

**`SpecRefinesO.annot_run`**: along any valid `sp1` run, the `sp2` run that the refinement maps it to
presents, event by event, what `ob` says of the `sp1` events. So every `sp2` channel's stream is a
function of the `sp1` streams. **`Exec.map_annot`**: the same for a run that refines `sp1`, cycle by
cycle. **`SpecRefines.OneToOne.toO`**: a one-to-one refinement (`OneToOne`) is one.

Pure Lean (no Mathlib, no hardware).
-/

namespace HDLProof.Theory

variable {S₁ C₁ O₁ R₁ S₂ C₂ O₂ R₂ : Type}

/-- **A spec refinement with outputs.** `SpecRefines` plus `outOK`: the `sp2` events of each allowed
`sp1` event present what `ob` says of the `sp1` event's channel, word and response. -/
structure SpecRefinesO (sp1 : Spec S₁ C₁ O₁ R₁) (sp2 : Spec S₂ C₂ O₂ R₂) (P1 : S₁ → Prop)
    extends SpecRefines sp1 sp2 P1 where
  ob    : C₁ → O₁ → R₁ → List (C₂ × (O₂ × R₂))
  outOK : ∀ s c r, P1 s → sp1.en s c = true →
    sp2.annot (π s) (dec s (c, r)) = ob c (sp1.out s c) r

namespace SpecRefinesO

variable {sp1 : Spec S₁ C₁ O₁ R₁} {sp2 : Spec S₂ C₂ O₂ R₂} {P1 : S₁ → Prop}
  (h : SpecRefinesO sp1 sp2 P1)

/-- **What a refined run presents.** Along a valid `sp1` run from a state where `P1` holds, the
`sp2` run it maps to presents, event by event, `ob` of the `sp1` events. -/
theorem annot_run : ∀ (u : List (Ev C₁ R₁)) (s : S₁), P1 s → sp1.Valid s u →
    sp2.annot (h.π s) (h.decList s u) = (sp1.annot s u).flatMap fun e => h.ob e.1 e.2.1 e.2.2
  | [], _, _, _ => rfl
  | (c, r) :: u, s, hP, ⟨he, hv⟩ => by
    have hr1 := (h.step s c r hP he).2
    simp only [SpecRefines.decList, Spec.annot, List.flatMap_cons]
    rw [Spec.annot_append, h.outOK s c r hP he, ← hr1]
    congr 1
    exact annot_run u _ (h.pres s c r hP he) hv

/-- The stream of an `sp2` channel along the mapped run is a function of the `sp1` events' channels,
words and responses. -/
theorem chan_run [DecidableEq C₂] (x : C₂) (u : List (Ev C₁ R₁)) (s : S₁) (hP : P1 s)
    (hv : sp1.Valid s u) :
    sp2.chan x (h.π s) (h.decList s u)
      = Spec.chanOf x ((sp1.annot s u).flatMap fun e => h.ob e.1 e.2.1 e.2.2) := by
  rw [Spec.chan_eq_annot, h.annot_run u s hP hv]

end SpecRefinesO

/-- **A run's presented events, through a refinement with outputs.** A run `X` refining `sp1` from a
state where `P1` holds: in every cycle from `R0` on, the events of the mapped run (`X.map`) present
`ob` of `X`'s events of that cycle. -/
theorem Exec.map_annot {sp1 : Spec S₁ C₁ O₁ R₁} {sp2 : Spec S₂ C₂ O₂ R₂} {P1 : S₁ → Prop}
    (h : SpecRefinesO sp1 sp2 P1) {X : Exec S₁ C₁ R₁} (hX : X.Refines sp1) (hP : P1 (X.arch X.R0)) :
    ∀ n, X.R0 ≤ n →
      sp2.annot ((X.map h.toSpecRefines).arch n) ((X.map h.toSpecRefines).evs n)
        = (sp1.annot (X.arch n) (X.evs n)).flatMap fun e => h.ob e.1 e.2.1 e.2.2 := by
  intro n hn
  exact h.annot_run (X.evs n) (X.arch n) (Exec.pres_arch h.pres hX hP n hn) (hX n hn).1

/-- **A one-to-one refinement is a refinement with outputs**: each `sp1` event is one `sp2` event on
channel `ch c`, presenting `obf c o` and receiving `rs c r`. -/
def SpecRefines.OneToOne.toO {sp1 : Spec S₁ C₁ O₁ R₁} {sp2 : Spec S₂ C₂ O₂ R₂} {P1 : S₁ → Prop}
    {h : SpecRefines sp1 sp2 P1} {ch : C₁ → C₂} {obf : C₁ → O₁ → O₂} {rs : C₁ → R₁ → R₂}
    (ho : h.OneToOne ch obf rs) : SpecRefinesO sp1 sp2 P1 where
  toSpecRefines := h
  ob c o r := [(ch c, (obf c o, rs c r))]
  outOK s c r hP he := by
    rw [ho.dec s c r hP he]
    simp only [Spec.annot, ho.out s c hP he]

end HDLProof.Theory
