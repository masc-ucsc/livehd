/-
`Check.RefMapExec` -- a checked implementation composed with an executable model of the same spec.

`refmap_compose` (`Check.RefMapCompose`) composes two implementations checked against one spec.
Here the second side is an executable model: any run `X : Theory.Exec` of the spec's channel spec
`specOf DS sp`, for example a simulator's run seen through a map of its states and steps. The
model's refinement of the spec (`X.Refines`) is proved about the model, once per spec; the
implementation's comes from the refinement-map check, once per design.

- **`refmap_compose_exec`** (from the checks' facts, as `compose_of_facts`): a checked
  implementation and a run of the model, from the same map state at `R0`, each answered by the same
  environment from its own history, show the same stream on every channel, on the common prefix,
  at any cycle count and any step count. Stalls are removed on both sides: a cycle in which no slot
  fires adds nothing to the implementation's stream, a step with no events nothing to the model's.
- `refmap_compose_exec_any`: the same in `interpretDesign`'s semantics, for verdicts of any route
  (`RefMapPasses`, `SpecFactsPass`). The model's side is stated on the spec's own map `spF` (the
  one its spec facts were checked on), so it names no design.
- `refmap_compose_exec_ref`: the same for fp verdicts (`RefMapChecked`, `SpecFactsChecked`).
- `PrefixAgree.isPrefix_of_length_le`, `PrefixAgree.eq_of_length_eq`: agreeing streams of which
  one is no longer than the other are a prefix of it; of the same length, equal. A result read off
  complete streams (an exit code, a console output) is then the same.
Mathlib-free.
-/
import HDLProof.Check.RefMapRef

namespace HDLProof.Theory

/-- Agreeing lists, the first no longer than the second: the first is a prefix of the second. -/
theorem PrefixAgree.isPrefix_of_length_le {α : Type} {xs ys : List α} (h : PrefixAgree xs ys)
    (hl : xs.length ≤ ys.length) : xs <+: ys := by
  refine ⟨ys.drop xs.length, ?_⟩
  apply List.ext_getElem?
  intro i
  rcases Nat.lt_or_ge i xs.length with hi | hi
  · rw [List.getElem?_append_left hi]
    have hy : i < ys.length := Nat.lt_of_lt_of_le hi hl
    rw [List.getElem?_eq_getElem hi, List.getElem?_eq_getElem hy]
    exact congrArg some (h i _ _ (List.getElem?_eq_getElem hi) (List.getElem?_eq_getElem hy))
  · rw [List.getElem?_append_right hi, List.getElem?_drop]
    congr 1
    omega

/-- Agreeing lists of the same length are equal. -/
theorem PrefixAgree.eq_of_length_eq {α : Type} {xs ys : List α} (h : PrefixAgree xs ys)
    (hl : xs.length = ys.length) : xs = ys :=
  (h.isPrefix_of_length_le (Nat.le_of_eq hl)).eq_of_length hl

end HDLProof.Theory

open Projection
namespace HDLProof.Check
open HDLProof.Sym HDLProof.Kit Std.Tactic.BVDecide Projection.MemProjection Projection.Hw
  Projection.HwMem Compiler

/-- **A checked implementation and an executable model of one spec show the same streams.** From
the checks' facts (`runRefMapOf_sound`, `runSpecFactsOf_sound`), as `compose_of_facts`: the
implementation's run meets its assumptions, the model's run `X` refines the same channel spec,
both start from the same map state at `R0`, and each is answered by the same environment `E` from
its own history. Then on every channel the implementation's observed and response words and the
model's agree on the common prefix, at any cycle count `nI` and any step count `nX`. -/
theorem refmap_compose_exec {DI DS : DesignCert} {sp : RefMapSpec} {s0 : StateM}
    {ins : Nat → RuntimeInput} (hAS : admitsWB DS = true) (hside : specSideOK DS sp = true)
    (hSF : SpecFactsOK DS sp) (hF : RefMapFacts DI DS sp s0 ins) (hg : ∀ n, Good DI sp s0 ins n)
    {X : Theory.Exec StateM Nat (List Int)} (hX : X.Refines (specOf DS sp))
    (hstart : X.arch X.R0 = alphaSt sp (outM DI s0 ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEX : X.Obeys (specOf DS sp) E) (hEI : ImplObeys DI sp s0 ins E) :
    ∀ nX nI x, Theory.PrefixAgree (X.stream (specOf DS sp) x nX) (implStream DI sp s0 ins x nI) := by
  obtain ⟨hXI, -⟩ := execOf_refines hAS hside hSF hF hg
  have hOI := implObeys_exec hAS hside hSF hF hg hEI
  have hN : SpecNorm sp (X.arch X.R0) := by rw [hstart]; exact (cycles_of hF hg 0).2
  intro nX nI x
  rw [implStream_eq hAS hside hSF hF hg]
  exact Theory.compose hSF.conf hX hXI hN hstart hEX hOI nX nI x

/-- **`refmap_compose_exec` in `interpretDesign`'s semantics.** `DI` passes the refinement-map
check against `DS` with the map `sp`, and `DS` passes the spec facts on a map `spF` of the same
spec; each verdict may come from any route (`.passes`). The model's run `X` refines `specOf DS spF`
(no design in it) and obeys `E`; the implementation's run meets its assumptions, starts from the
model's state at `R0`, and obeys `E`. Then on every channel the model's stream and the
implementation's agree on the common prefix, at any step count and any cycle count. -/
theorem refmap_compose_exec_any {DI DS : DesignCert} {sp spF : RefMapSpec} {s0 : StateM}
    (hD : RefMapPasses DI DS sp s0) (hF : SpecFactsPass DS spF) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    {X : Theory.Exec StateM Nat (List Int)} (hX : X.Refines (specOf DS spF))
    (hstart : X.arch X.R0 = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEX : X.Obeys (specOf DS spF) E) (hEI : ImplObeysR DI sp (StateM.denote s0) ins E) :
    ∀ nX nI x, Theory.PrefixAgree (X.stream (specOf DS spF) x nX)
      (implStreamR DI sp (StateM.denote s0) ins x nI) := by
  obtain ⟨hAS, hFD, hd⟩ := passes_parts hD hins
  obtain ⟨hside, hSF⟩ := specFacts_pass hF hfa
  rw [specOf_same hfa] at hX hEX ⊢
  intro nX nI x
  rw [← implStream_ref hd]
  exact refmap_compose_exec hAS hside hSF hFD (fun n => (good_ref hd n).mpr (hg n)) hX
    (by rw [hd]; exact hstart) hEX ((implObeys_ref hd E).mpr hEI) nX nI x

/-- `refmap_compose_exec_any` for fp verdicts. -/
theorem refmap_compose_exec_ref {sf wf sfS wfS sfF wfF : Nat} {DI DS : DesignCert}
    {sp spF : RefMapSpec} {s0 : StateM}
    (hD : RefMapChecked sf wf sfS wfS DI DS sp s0) (hF : SpecFactsChecked sfF wfF DS spF)
    (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    {X : Theory.Exec StateM Nat (List Int)} (hX : X.Refines (specOf DS spF))
    (hstart : X.arch X.R0 = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEX : X.Obeys (specOf DS spF) E) (hEI : ImplObeysR DI sp (StateM.denote s0) ins E) :
    ∀ nX nI x, Theory.PrefixAgree (X.stream (specOf DS spF) x nX)
      (implStreamR DI sp (StateM.denote s0) ins x nI) :=
  refmap_compose_exec_any hD.passes hF.passes hfa hins hg hX hstart hEX hEI

end HDLProof.Check
