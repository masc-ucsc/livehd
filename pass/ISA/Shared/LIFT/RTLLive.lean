/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT and an RTL design: progress (the design shows all of LIFT's events)

`RTL.lean`'s `fast_rtl_streams` is a safety statement: the engine's streams and the design's agree
on their common prefix. A design that stalls forever satisfies it. This file adds progress: when
the environment's requirements are just (a request held long enough is answered; for a memory,
`mem_valid` held ⇒ eventually `mem_ready`), the design shows every event the engine's run shows,
on every channel, at some cycle. With the safety statement, the engine's stream is then a prefix of
the design's: equal up to the engine's length.

- `Live.live` (generic, about any confluent channel spec; `HDLProof.Theory`'s terms): a run `u` of
  the spec, and a growing sequence of runs `V m` from the same state, answered by the same
  environment, such that every channel allowed at the end of `V m` gets one more event in some
  later `V m'`. Then some `V m` has at least as many events as `u` on every channel. The proof moves
  the first event of `u`'s channel to the front of `V`'s runs (`Spec.move_front`, Kahn's argument)
  and goes on with the rest. It is a generic lemma; it sits here, beside its one use, because
  `HDLProof/Theory/` is not edited from this route.
- `fast_rtl_live_any` / `fast_rtl_live`: `fast_rtl_streams`'s hypotheses, plus justice of the
  design's environment requirements (`(progOfR DI sp r0 ins).Just`) and a rank for every channel of
  the map (`sp.chans`). For every step count `n` there is a cycle `m` at which, on every channel,
  the engine's stream is a prefix of the design's. The design's progress is
  `HDLProof.Theory.channel_progress` on the checked rank obligations (`Check.progOf_sound`).

No cycle bound is stated. `HDLProof.Theory.helpful_bound` bounds the helpful cycles of a wait by the
rank at its start, but the cycles spent waiting for the environment (a memory not yet ready) are
not helpful, and justice puts no bound on them. A cycle bound needs a bounded-latency environment.

Mathlib-free, no ISA.
-/
import LIFT.RTL

namespace LIFT

open HDLProof HDLProof.Sym HDLProof.Check Compiler Projection Projection.MemProjection

namespace Live

open HDLProof.Theory

variable {S C O R : Type}

/-- A channel's stream over two runs in a row. -/
theorem chan_append [DecidableEq C] (sp : Spec S C O R) (x : C) :
    ∀ (u v : List (Ev C R)) (s : S), sp.chan x s (u ++ v) = sp.chan x s u ++ sp.chan x (sp.run s u) v
  | [], _, _ => rfl
  | (c, r) :: u, v, s => by
    simp only [List.cons_append, Spec.chan, Spec.run, chan_append sp x u v, List.append_assoc]

/-- A longer run has a longer stream on every channel. -/
theorem chan_length_le [DecidableEq C] (sp : Spec S C O R) (x : C) (s : S) {u v : List (Ev C R)}
    (h : u <+: v) : (sp.chan x s u).length ≤ (sp.chan x s v).length := by
  obtain ⟨t, rfl⟩ := h
  rw [chan_append, List.length_append]; omega

/-- A run with an event on channel `c` has a nonempty stream on `c`. -/
theorem chan_pos [DecidableEq C] (sp : Spec S C O R) (c : C) :
    ∀ (u : List (Ev C R)) (s : S), (∃ e ∈ u, e.1 = c) → 0 < (sp.chan c s u).length
  | [], _, ⟨_, he, _⟩ => by cases he
  | (d, p) :: u, s, ⟨e, he, hec⟩ => by
    simp only [Spec.chan, List.length_append]
    by_cases hd : d = c
    · have h1 : (if d = c then [(sp.out s d, p)] else []).length = 1 := by simp [hd]
      omega
    · rcases List.mem_cons.mp he with rfl | he
      · exact absurd hec hd
      · have := chan_pos sp c u (sp.δ s d p) ⟨e, he, hec⟩; omega

/-- Moving the first `c` event to the front keeps the end state (`Spec.move_front` keeps the
streams; this is its end state). -/
theorem run_move_front {sp : Spec S C O R} {P : S → Prop} (hc : sp.Confluent P) {c : C} (q : R)
    (z : List (Ev C R)) :
    ∀ (w : List (Ev C R)) (s : S), P s → sp.en s c = true → Spec.Free c w →
      sp.Valid s (w ++ (c, q) :: z) → sp.run s ((c, q) :: (w ++ z)) = sp.run s (w ++ (c, q) :: z)
  | [], _, _, _, _, _ => rfl
  | (d, p) :: w, s, hP, hen, hfree, hval => by
    have hdc : d ≠ c := hfree (d, p) (List.mem_cons_self ..)
    have hcd : c ≠ d := fun e => hdc e.symm
    have hd : sp.en s d = true := hval.1
    have ih := run_move_front hc q z w (sp.δ s d p) (hc.pres s d p hP hd)
      (hc.persist s d c p hP hdc hd hen) (fun e he => hfree e (List.mem_cons_of_mem _ he)) hval.2
    show sp.run (sp.δ (sp.δ s c q) d p) (w ++ z) = sp.run (sp.δ s d p) (w ++ (c, q) :: z)
    rw [← ih, hc.comm s c d q p hP hcd hen hd]
    rfl

/-- A prefix chain: `V a` is a prefix of `V b` for `a ≤ b`. -/
theorem prefix_mono {α : Type} {V : Nat → List α} (h : ∀ m, V m <+: V (m + 1)) :
    ∀ a b, a ≤ b → V a <+: V b := by
  intro a b hab
  induction b with
  | zero => rw [Nat.le_zero.mp hab]; exact List.prefix_refl _
  | succ b ih =>
    rcases Nat.lt_or_ge a (b + 1) with h' | h'
    · exact (ih (by omega)).trans (h b)
    · rw [show a = b + 1 by omega]; exact List.prefix_refl _

/-- **Kahn progress.** Let `u` be a run of a confluent spec from `s`, answered by `E`. Let `V m` be a
growing sequence of runs from `s`, each answered by `E`, such that a channel allowed at the end of
`V m` has more events in some later `V m'`. Then some `V m` has at least as many events as `u` on
every channel. -/
theorem live [DecidableEq C] {sp : Spec S C O R} {P : S → Prop} (hc : sp.Confluent P) :
    ∀ (u : List (Ev C R)) (s : S) (E : Env C O R) (V : Nat → List (Ev C R)),
      P s → sp.Valid s u → sp.Obeys E s u →
      (∀ m, V m <+: V (m + 1)) →
      (∀ m, sp.Valid s (V m) ∧ sp.Obeys E s (V m)) →
      (∀ m c, sp.en (sp.run s (V m)) c = true →
        ∃ m', (sp.chan c s (V m)).length < (sp.chan c s (V m')).length) →
      ∃ m, ∀ x, (sp.chan x s u).length ≤ (sp.chan x s (V m)).length
  | [], _, _, _, _, _, _, _, _, _ => ⟨0, fun _ => by simp [Spec.chan]⟩
  | (c, r) :: u, s, E, V, hP, hu, huo, hmono, hV, hprog => by
    have hen : sp.en s c = true := hu.1
    have hr : r = E c [sp.out s c] := huo.1
    have hmono' := prefix_mono hmono
    -- some `V m1` has an event on `c`
    have hm1 : ∃ m1, ¬ Spec.Free c (V m1) := by
      by_cases hf0 : Spec.Free c (V 0)
      · have he := Spec.en_run hc (V 0) s hP (hV 0).1 hf0 hen
        obtain ⟨m', hm'⟩ := hprog 0 c he
        refine ⟨m', fun hf => ?_⟩
        rw [Spec.chan_free (V 0) s hf0, Spec.chan_free (V m') s hf] at hm'
        exact absurd hm' (Nat.lt_irrefl 0)
      · exact ⟨0, hf0⟩
    obtain ⟨m1, hnf⟩ := hm1
    obtain ⟨w, q, z, hw, hsplit⟩ : ∃ w q z, Spec.Free c w ∧ V m1 = w ++ (c, q) :: z := by
      rcases Spec.split_first c (V m1) with h | h
      · exact absurd h hnf
      · exact h
    -- the runs after `m1`: `V m1` then the rest
    let ext : Nat → List (Ev C R) := fun m => (V (m1 + m)).drop (V m1).length
    have hext : ∀ m, V (m1 + m) = w ++ (c, q) :: (z ++ ext m) := by
      intro m
      have h1 : V m1 ++ ext m = V (m1 + m) := List.prefix_iff_eq_append.mp (hmono' m1 (m1 + m) (by omega))
      rw [← h1, hsplit]; simp
    -- the first `c` event moved to the front
    have hmf : ∀ m, sp.Valid s ((c, q) :: (w ++ (z ++ ext m))) ∧ sp.Obeys E s ((c, q) :: (w ++ (z ++ ext m))) ∧
        (∀ x, sp.chan x s ((c, q) :: (w ++ (z ++ ext m))) = sp.chan x s (V (m1 + m))) ∧
        sp.run s ((c, q) :: (w ++ (z ++ ext m))) = sp.run s (V (m1 + m)) := by
      intro m
      have hv := (hV (m1 + m)).1
      have ho := (hV (m1 + m)).2
      rw [hext m] at hv ho ⊢
      obtain ⟨-, h1, h2, h3⟩ := Spec.move_front hc q (z ++ ext m) w s E hP hen hw hv ho
      exact ⟨h1, h2, h3, run_move_front hc q (z ++ ext m) w s hP hen hw hv⟩
    have hq : q = r := by rw [hr]; exact (hmf 0).2.1.1
    subst hq
    -- the rest, from the state after the first event
    let V' : Nat → List (Ev C R) := fun m => w ++ (z ++ ext m)
    have hchan' : ∀ m x, sp.chan x s (V (m1 + m))
        = (if c = x then [(sp.out s c, q)] else []) ++ sp.chan x (sp.δ s c q) (V' m) := by
      intro m x; rw [← (hmf m).2.2.1 x]; rfl
    have hmonoV' : ∀ m, V' m <+: V' (m + 1) := by
      intro m
      have h1 : V m1 ++ ext m = V (m1 + m) := (List.prefix_iff_eq_append.mp (hmono' m1 (m1 + m) (by omega)))
      have h2 : V m1 ++ ext (m + 1) = V (m1 + (m + 1)) :=
        (List.prefix_iff_eq_append.mp (hmono' m1 (m1 + (m + 1)) (by omega)))
      have h3 : V (m1 + m) <+: V (m1 + (m + 1)) := hmono' _ _ (by omega)
      rw [← h1, ← h2] at h3
      have h4 : ext m <+: ext (m + 1) := (List.prefix_append_right_inj (V m1)).mp h3
      exact (List.prefix_append_right_inj w).mpr ((List.prefix_append_right_inj z).mpr h4)
    obtain ⟨m, hm⟩ := live hc u (sp.δ s c q) (E.push c (sp.out s c)) V' (hc.pres s c q hP hen) hu.2 huo.2
      hmonoV' (fun m => ⟨(hmf m).1.2, (hmf m).2.1.2⟩)
      (fun m d hd => by
        have hd' : sp.en (sp.run s (V (m1 + m))) d = true := by rw [← (hmf m).2.2.2]; exact hd
        obtain ⟨m', hm'⟩ := hprog (m1 + m) d hd'
        let M := max m' (m1 + m)
        have hle : (sp.chan d s (V m')).length ≤ (sp.chan d s (V M)).length :=
          chan_length_le sp d s (hmono' _ _ (Nat.le_max_left _ _))
        refine ⟨M - m1, ?_⟩
        have e1 := hchan' m d
        have e2 := hchan' (M - m1) d
        rw [show m1 + (M - m1) = M by omega] at e2
        have := congrArg List.length e1
        have := congrArg List.length e2
        simp only [List.length_append] at *
        omega)
    refine ⟨m1 + m, fun x => ?_⟩
    have e := congrArg List.length (hchan' m x)
    have hx := hm x
    simp only [Spec.chan, List.length_append] at e ⊢
    omega

end Live

variable {Ref σ : Type}

/-- **LIFT's streams are prefixes of an RTL design's, under justice (progress), for verdicts of any
route.** `fast_rtl_streams_any`'s hypotheses, and:
- `hJ`: the design's environment requirements are just (`HDLProof.Theory.Progress.Just` of the
  progress data read from the design's ports: a requirement enabled from some cycle on is
  eventually met);
- `hrank`: every channel of the design's map has a rank (the refinement-map check then proved its
  rank obligations).

Then for every step count `n` of the engine there is a cycle `m` of the design at which, on every
channel, the engine's stream is a prefix of the design's: the design has shown all of those events,
and the same ones. -/
theorem fast_rtl_live_any {Eng : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (hEng : Eng.SoundWith R Inv) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (Eng.load img tohost))
    {DS : DesignCert} {spF : RefMapSpec} (hF : SpecFactsPass DS spF)
    (M : EventMap Ref StateM Nat (List Int))
    (hP : (R.exec M (R.start img tohost)).Refines (specOf DS spF))
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM}
    (hD : RefMapPasses DI DS sp s0) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (R.start img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEP : (R.exec M (R.start img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E)
    (hJ : (progOfR DI sp (StateM.denote s0) ins).Just)
    (hrank : ∀ (c : Nat) (ch : ChanS), sp.chans[c]? = some ch → ch.rank.isSome = true) :
    ∀ n, ∃ m, ∀ x, (Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n <+:
      implStreamR DI sp (StateM.denote s0) ins x m := by
  intro n
  have hagree := fast_rtl_streams_any hEng img tohost hl hF M hP hD hfa hins hg hstart hEP hED
  have hex := hEng.exec_eq M hl
  rw [hEng.load img tohost] at hex
  obtain ⟨hAS, hFD, hd⟩ := passes_parts hD hins
  obtain ⟨hside, hSF⟩ := specFacts_pass hF hfa
  have hg' : ∀ n, Good DI sp s0 ins n := fun n => (good_ref hd n).mpr (hg n)
  obtain ⟨hXI, -⟩ := execOf_refines hAS hside hSF hFD hg'
  have hOI := implObeys_exec hAS hside hSF hFD hg' ((implObeys_ref hd E).mpr hED)
  rw [specOf_same hfa] at hP hEP
  let X := R.exec M (R.start img tohost)
  let XI := execOf DI sp s0 ins
  have hs : XI.arch XI.R0 = X.arch X.R0 := by
    show alphaSt sp (outM DI s0 ins sp.R0) = M.st (R.start img tohost)
    rw [hd, hstart]
  -- the design's progress, as more events in a later prefix of its run
  have hprog : ∀ m c, (specOf DS sp).en ((specOf DS sp).run (XI.arch XI.R0) (XI.upTo m)) c = true →
      ∃ m', ((specOf DS sp).chan c (XI.arch XI.R0) (XI.upTo m)).length
        < ((specOf DS sp).chan c (XI.arch XI.R0) (XI.upTo m')).length := by
    intro m c hen
    let n0 := max m XI.R0
    have hrun : (specOf DS sp).run (XI.arch XI.R0) (XI.upTo m) = XI.arch n0 := by
      rcases Nat.lt_or_ge m XI.R0 with h | h
      · rw [Theory.Exec.upTo_le m (Nat.le_of_lt h)]
        show XI.arch XI.R0 = XI.arch (max m XI.R0)
        rw [Nat.max_eq_right (Nat.le_of_lt h)]
      · have := (Theory.Exec.upTo_valid hXI (m - XI.R0)).2
        rw [show XI.R0 + (m - XI.R0) = m by omega] at this
        rw [this]; show XI.arch m = XI.arch (max m XI.R0); rw [Nat.max_eq_left h]
    rw [hrun] at hen
    cases hch : sp.chans[c]? with
    | none => simp [specOf, hch] at hen
    | some ch =>
      have hr := hrank c ch hch
      obtain ⟨r, hrk⟩ : ∃ r, ch.rank = some r := Option.isSome_iff_exists.mp hr
      obtain ⟨ro, so⟩ := r
      obtain ⟨m', hm', e, he, hec⟩ := Theory.channel_progress hSF.conf hXI (cycles_of hFD hg' 0).2
        (progOf_sound hFD hg' hch hrk) (by rw [progOf_ref hd]; exact hJ) n0 (Nat.le_max_right _ _) hen
      refine ⟨m' + 1, ?_⟩
      have hR0 : XI.R0 ≤ m' := by have := Nat.le_max_right m XI.R0; omega
      have hup : XI.upTo (m' + 1) = XI.upTo m' ++ XI.evs m' := by
        simp only [Theory.Exec.upTo, hR0, ↓reduceIte]
      rw [hup, Live.chan_append, List.length_append]
      have h1 := Live.chan_length_le (specOf DS sp) c (XI.arch XI.R0)
        (Theory.Exec.upTo_prefix (X := XI) m m' (by have := Nat.le_max_left m XI.R0; omega))
      have h2 := Live.chan_pos (specOf DS sp) c (XI.evs m')
        ((specOf DS sp).run (XI.arch XI.R0) (XI.upTo m')) ⟨e, he, hec⟩
      omega
  obtain ⟨m, hm⟩ := Live.live hSF.conf (X.upTo n) (XI.arch XI.R0) E XI.upTo
    (cycles_of hFD hg' 0).2 (by rw [hs]; exact Theory.Exec.upTo_valid' hP n) (by rw [hs]; exact hEP n)
    (fun m => Theory.Exec.upTo_prefix (X := XI) m (m + 1) (Nat.le_succ m))
    (fun m => ⟨Theory.Exec.upTo_valid' hXI m, hOI m⟩) hprog
  refine ⟨m, fun x => ?_⟩
  have hlen : ((Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n).length
      ≤ (implStreamR DI sp (StateM.denote s0) ins x m).length := by
    rw [hex, specOf_same hfa, ← implStream_ref hd, implStream_eq hAS hside hSF hFD hg']
    show ((specOf DS sp).chan x (X.arch X.R0) (X.upTo n)).length
      ≤ ((specOf DS sp).chan x (XI.arch XI.R0) (XI.upTo m)).length
    have := hm x
    rw [hs] at this ⊢
    exact this
  exact (hagree n m x).isPrefix_of_length_le hlen

/-- **LIFT's streams are prefixes of an RTL design's, under justice** (`fast_rtl_live_any` for the
verdicts `sym_refmap` emits on fp). -/
theorem fast_rtl_live {Eng : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (hEng : Eng.SoundWith R Inv) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (Eng.load img tohost))
    {DS : DesignCert} {spF : RefMapSpec} {sfF wfF : Nat} (hF : SpecFactsChecked sfF wfF DS spF)
    (M : EventMap Ref StateM Nat (List Int))
    (hP : (R.exec M (R.start img tohost)).Refines (specOf DS spF))
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI DS sp s0) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (R.start img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEP : (R.exec M (R.start img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E)
    (hJ : (progOfR DI sp (StateM.denote s0) ins).Just)
    (hrank : ∀ (c : Nat) (ch : ChanS), sp.chans[c]? = some ch → ch.rank.isSome = true) :
    ∀ n, ∃ m, ∀ x, (Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n <+:
      implStreamR DI sp (StateM.denote s0) ins x m :=
  fast_rtl_live_any hEng img tohost hl hF.passes M hP hD.passes hfa hins hg hstart hEP hED hJ hrank

end LIFT
