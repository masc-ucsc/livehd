/-
`Check.ProdRefWire` -- a wired system through a product verdict: the system theorem's last step.

`Check.refmap_wireN` gives a run of `Theory.Spec.prodN (leafSpecs L) (schedPD L sched)` from N leaf
verdicts; `Check.prodRef_exec` takes a run of `prodSpec DSs ps` (a product verdict's product) to the
end spec. This file joins them:
- `wired_start`: the system's start meets every component's `init` constants and shape, from each
  leaf verdict's base (its map's `init` lines);
- `sched_admitted`: every event of the system's run is admitted by a guard when every schedule
  entry's event is;
- `wired_prodRef`: when the verdict's components and product channels are the leaves' specs and the
  schedule's entries, the system run refines the end spec through the map, and up to every cycle its
  visible events (the end spec's channels `vis` accepts) are a hidden trace of the end spec;
- `wireOutB`, `wireOut_sound`, `piOf_wire`: a glue output that passes one input through (its slot
  is that input's source and no node writes it: a decided check) makes the end spec's register, in
  the mapped state, that component flop (resized and normalized).
Mathlib-free.
-/
import HDLProof.Check.ProdRef

open Projection
namespace HDLProof.Check
open HDLProof.Sym HDLProof.Kit Compiler

/-- **The start of a wired system meets the components' `init` constants.** Each leaf's verdict's
base: its map at `R0` meets its `init` lines and is normalized. A component whose `init` constants
are among its leaf map's, and whose spec is the leaf's, starts in a state the product check covers. -/
theorem wired_start {L : Nat → LeafR} {N R0 : Nat} {ps : ProdSpec}
    (hD : ∀ i, i < N → RefMapPasses (L i).DI (L i).DS (L i).sp (L i).s0)
    (hins : ∀ i, i < N → ∀ n, ((L i).ins n).toList.map BV.width = (L i).sp.inv.inW)
    (hg : ∀ i, i < N → ∀ n, GoodR (L i).DI (L i).sp (StateM.denote (L i).s0) (L i).ins n)
    (hR0 : ∀ i, i < N → (L i).sp.R0 = R0)
    (hsame : ∀ i, i < N → SameSpec (L i).sp (ps.comps.getD i default).rm)
    (hinit : ∀ i, i < N → ∀ (k : Nat) (v : Int),
      (ps.comps.getD i default).init[k]? = some (InitE.cnst v) → (L i).sp.init[k]? = some (InitE.cnst v)) :
    ∀ i, i < N → SpecNorm (ps.comps.getD i default).rm (leafStates L N R0 i)
      ∧ InitC (ps.comps.getD i default) (leafStates L N R0 i) := by
  intro i hi
  obtain ⟨-, hF, hd⟩ := passes_parts (hD i hi) (hins i hi)
  have hb := hF.base ((good_ref hd _).mpr (hg i hi _))
  simp only [hd, hR0 i hi] at hb
  have hl : leafStates L N R0 i = alphaSt (L i).sp (refOut (L i).DI (StateM.denote (L i).s0) (L i).ins R0) := by
    simp [leafStates, hi]
  rw [hl]
  refine ⟨(specNorm_same (hsame i hi) _).mp hb.2.2, ?_⟩
  intro k v hk
  exact hb.1 k _ (hinit i hi k v hk)

theorem evsFrom_admitted {L : Nat → LeafR} {n : Nat} {G : Nat → List Int → Prop} :
    ∀ (es : List SchedE) (m : Nat),
      (∀ j e ev, es[j]? = some e → entryEv L n (m + j) e = some ev → G ev.1 ev.2) →
      ∀ ev ∈ evsFrom L n m es, G ev.1 ev.2
  | [], _, _, ev, hev => by simp [evsFrom] at hev
  | x :: es, m, h, ev, hev => by
    simp only [evsFrom, List.mem_append] at hev
    rcases hev with hx | hr
    · cases he : entryEv L n m x with
      | none => rw [he] at hx; simp at hx
      | some ev' =>
        rw [he] at hx
        simp only [List.mem_singleton] at hx
        rw [hx]
        exact h 0 x ev' rfl (by simpa using he)
    · exact evsFrom_admitted es (m + 1) (fun j e ev' hj hev' => h (j + 1) e ev' (by simpa using hj)
        (by rw [show m + (j + 1) = m + 1 + j by omega]; exact hev')) ev hr

/-- **Every event of a wired system's run is admitted** when every schedule entry's event, at every
cycle from `R0` on, is. -/
theorem sched_admitted {L : Nat → LeafR} {sched : List SchedE} {N R0 : Nat} {G : Nat → List Int → Prop}
    (h : ∀ n, R0 ≤ n → ∀ k e ev, sched[k]? = some e → entryEv L n k e = some ev → G ev.1 ev.2) :
    (schedExec L sched N R0).Admitted G := by
  intro n hn ev hev
  exact evsFrom_admitted sched 0 (fun j e ev' hj hev' => h n hn j e ev' hj (by simpa using hev')) ev hev

/-- **A wired system through a product verdict.** The leaves' runs refine the product of their
specs (`refmap_wireN`'s conclusion, `hX`); the verdict's components are the leaves' specs (`hDS`,
`hSS`, for every index: a leaf from `N` on is the default one) and its product channels the
schedule's entries (`hents`); the system starts where every component meets its `init` constants
(`h0`, from `wired_start`) and the guard admits every event (`hG`, from `sched_admitted`). Then the
system run refines the product, it refines the end spec through the map from a state meeting the
end spec's `init` constants, and up to every cycle its events mapped by `obOf` with the end spec's
channels outside `vis` hidden are a hidden trace of the end spec. -/
theorem wired_prodRef {L : Nat → LeafR} {sched : List SchedE} {N R0 : Nat}
    {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (hP : ProdRefPasses DSs DE DG ps)
    (hX : (schedExec L sched N R0).Refines (Theory.Spec.prodN (leafSpecs L) (schedPD L sched)))
    (hDS : ∀ i, (L i).DS = DSs.getD i default)
    (hSS : ∀ i, SameSpec (L i).spF (ps.comps.getD i default).rm)
    (hents : ps.ents = schedEnts L sched)
    (hslots : ∀ e ∈ sched, match e with
      | .solo i s | .wire i s _ _ _ => ((L i).sp.slots[s]?).isSome)
    (h0 : ∀ i, i < ps.comps.length →
      SpecNorm (ps.comps.getD i default).rm (leafStates L N R0 i)
        ∧ InitC (ps.comps.getD i default) (leafStates L N R0 i))
    (hG : (schedExec L sched N R0).Admitted (GOf ps)) :
    (schedExec L sched N R0).Refines (prodSpec DSs ps)
    ∧ (Theory.Exec.mapG hP.toRef (schedExec L sched N R0)).Refines (specOf DE ps.E.rm)
    ∧ InitC ps.E (piOf DG ps (leafStates L N R0))
    ∧ ∀ (vis : Nat → Bool) (n : Nat), (specOf DE ps.E.rm).HTrace vis (piOf DG ps (leafStates L N R0))
        (((prodSpec DSs ps).annot (leafStates L N R0) ((schedExec L sched N R0).upTo n)).flatMap
          fun e => Theory.hideA vis (obOf ps e.1 e.2.1 e.2.2)) := by
  have heq : Theory.Spec.prodN (leafSpecs L) (schedPD L sched) = prodSpec DSs ps := by
    unfold prodSpec
    have h1 : leafSpecs L = compSpec DSs ps := by
      funext i
      simp only [leafSpecs, compSpec, hDS i]
      exact specOf_same (hSS i)
    have h2 : schedPD L sched = pdOf ps := by
      rw [schedPD_eq hslots]
      funext k
      simp only [pdOf, hents]
    rw [h1, h2]
  have hX' : (schedExec L sched N R0).Refines (prodSpec DSs ps) := heq ▸ hX
  have h := prodRef_exec hP hX' h0 hG
  exact ⟨hX', h.1, h.2.1, h.2.2⟩

/-! ## A glue output that passes one input through -/

/-- **Output `o` of `D` passes input `k` through**: the output's slot is the source `input k w` of
the output's width, and no node writes that slot. A decided check of the certificate. -/
def wireOutB (D : DesignCert) (o k : Nat) : Bool :=
  match D.outputs[o]? with
  | some od => (match D.sources[od.slot]? with
      | some (.input k' w) => k' == k && w == od.width
      | _ => false) && !(D.topo.contains od.slot)
  | none => false

theorem evalGraphG_notin {V : Type} [NodeSemantics V] {G : GraphCert} :
    ∀ (ns : List Nat) (rho : Nat → V) (j : Nat), j ∉ ns → evalGraphG ns G rho j = rho j
  | [], _, _, _ => rfl
  | n :: ns, rho, j, h => by
    simp only [List.mem_cons, not_or] at h
    simp only [evalGraphG]
    rw [evalGraphG_notin ns _ j h.2]
    simp [envSetG, h.1]

/-- **What `wireOutB` gives**: in every step, the output is the input resized to the output's width. -/
theorem wireOut_sound {D : DesignCert} {o k w : Nat} (h : wireOutB D o k = true)
    (hw : (D.outputs[o]?).map (·.width) = some w) (e : ClockEdges) (i : RuntimeInput) (s : RuntimeState) :
    (interpretDesign D e i s).outputs[o]? = some (bv_resize w (bv_resize w (i[k]?.getD (mk_bv w 0)))) := by
  unfold wireOutB at h
  cases hod : D.outputs[o]? with
  | none => rw [hod] at h; cases h
  | some od =>
    rw [hod] at h hw
    simp only [Option.map_some, Option.some.injEq] at hw
    subst hw
    simp only [Bool.and_eq_true, Bool.not_eq_eq_eq_not, Bool.not_true] at h
    obtain ⟨hs, ht⟩ := h
    cases hsd : D.sources[od.slot]? with
    | none => rw [hsd] at hs; cases hs
    | some sd =>
      rw [hsd] at hs
      cases sd with
      | input k' w' =>
        simp only [Bool.and_eq_true, beq_iff_eq] at hs
        obtain ⟨rfl, rfl⟩ := hs
        have hn : od.slot ∉ D.topo := by
          intro hm
          have : D.topo.contains od.slot = true := List.contains_iff_mem.mpr hm
          rw [this] at ht; cases ht
        simp only [interpretDesign, Array.getElem?_map, hod, Option.map_some]
        rw [show D.toGraphCert.topo = D.topo from rfl, evalGraphG_notin _ _ _ hn]
        simp [srcEnv, hsd, sourceValue, CertVal.asBV]
      | _ => simp at hs

/-- **A product verdict's map reads a passed-through glue output**: when E's register `r` is glue
output `o` (of width `w`) and `o` passes the glue's input `k` (a component flop in the glue's input
order), E's register `r` in the mapped state is that flop, resized to `w` and normalized. -/
theorem piOf_wire {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (hP : ProdRefPasses DSs DE DG ps) {σ : Nat → StateM}
    (hsz : ∀ i, i < ps.comps.length → (σ i).flops.size = (ps.comps.getD i default).LS.fws.length)
    {r o k w : Nat} (ha : ps.alpha[r]? = some o) (hw : wireOutB DG o k = true)
    (hwd : (DG.outputs[o]?).map (·.width) = some w) :
    (piOf DG ps σ).flops[r]?
      = some (normBV (bv_resize w (bv_resize w ((glueIn ps.comps.length σ)[k]?.getD (mk_bv w 0))))) := by
  obtain ⟨RSs, RE, RG, pfB, pfS, -, -, -, -, hAG, hc⟩ := hP
  have hside := (side_parts (pr_parts hc).1).2.2.2.1
  have hrt := glue_runtime hside (glueIn_size hsz)
  have hden := (resM_spec hAG hrt).2.1
  have houts : glueOuts DG ps σ = (interpretDesign DG (edgesAll DG) (glueIn ps.comps.length σ)
      (StateM.denote glueState)).outputs := by
    unfold glueOuts; rw [← hden]; rfl
  have hwo := wireOut_sound hw hwd (edgesAll DG) (glueIn ps.comps.length σ) (StateM.denote glueState)
  simp only [piOf, flopSt, outsVals, List.getElem?_toArray, List.getElem?_map, ha, Option.map_some, houts,
    Array.getD_eq_getD_getElem?, hwo, Option.getD_some]

end HDLProof.Check
