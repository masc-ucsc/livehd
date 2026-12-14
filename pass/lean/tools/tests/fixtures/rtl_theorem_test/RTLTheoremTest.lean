/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# A toy instance of `LIFT.fast_rtl_streams` (milestone M3a's self-test)

The spec is a certificate exported by lhd (`pass/lean/tools/tests/fixtures/rtl_theorem_test/ctrS.sv`): a
4-bit counter whose one channel, `step`, is always allowed, presents the count and adds 1. Its
literal is `LIFT.RTLTheoremTest.ctrS_designCert` (`RTLTheoremTestCert.lean`, the certificate half of lhd's
`ctrS_Lgraph.lean`, cut by `cert_module.py`), so the kernel can evaluate it.

- `ctrRef`, `ctrEngine`: the executable model, a reference (the count, `Fin 16`) and an engine
  whose own state is the number of steps run, its view the count; `ctrEngine_sound`: the contract.
- `ctrEvents`: each step is one `step` event, with no response; the count `c` stands for the spec
  state `flopSt [mk_bv 4 c]`.
- `ctr_interp`: the spec certificate's step on each of its 16 states, by evaluating
  `interpretDesign` in the kernel (`decide +kernel`).
- `ctr_refines`, `ctr_obeys`: the model's side of `fast_rtl_streams` (`hP` and its environment),
  proved; `admitsWB` and the spec's side condition come from the spec facts' verdict.
- **`rtl_streams`**: for every design that passes the refinement-map check against the toy spec
  (`hD`, with a map that starts the count at 0), the engine's stream and the design's agree.

`pass/lean/tools/tests/rtl_theorem_test.sh` runs the check on the toy design `ctrI` (passes) and its
mutant `ctrM` (fails), and applies `rtl_streams` to the two verdicts `sym_refmap` emits.
-/
import LIFT.RTL
import RTLTheoremTestCert

namespace LIFT.RTLTheoremTest

open HDLProof HDLProof.Sym HDLProof.Kit HDLProof.Check Compiler Projection Projection.MemProjection
  Projection.Hw Projection.HwMem

/-- The toy spec's channel `step`: allowed when output 1 (`ok`) is nonzero, presents output 0 (`c_o`). -/
def ctrChan : ChanS := { allow := { out := 1, nz := true }, obsOut := [0] }

/-- The toy spec's map, as `sym_refmap specfacts` builds it from `ctrS.refmap` (only its spec side,
`SameSpec`, matters here). -/
def ctrSpec : RefMapSpec :=
  { inv := { conjs := [], hyps := [], split := [], asmOut := none, asmIn := [], fuel := 33, inW := [],
             L := { fws := [4], mds := [] } },
    R0 := 1, active := none, alpha := [0], init := [.free], chans := [ctrChan], slots := [],
    reqs := [], groups := [[0]], hyps := [], split := none,
    fuelS := 33, specInW := [], LS := { fws := [4], mds := [] } }

/-- The model's reference: a 4-bit count from 0; a step adds 1; it never ends. -/
def ctrRef : IsaRef (Fin 16) where
  start _ _ := 0
  step c := some (c + 1)
  done _ := false

/-- The count a number of steps stands for. -/
def ctrView (n : Nat) : Fin 16 := ⟨n % 16, Nat.mod_lt _ (by decide)⟩

/-- The model's engine: its own state is the number of steps run. -/
def ctrEngine : IsaEngine (Fin 16) Nat :=
  IsaEngine.ofStep "ctr" (fun _ _ => 0) (fun n => some (n + 1)) (fun _ => false) ctrView (fun _ _ => none)

/-- The engine has the contract. -/
theorem ctrEngine_sound : ctrEngine.SoundWith ctrRef (fun _ => True) :=
  IsaEngine.ofStep_sound _ _ _ _ _ _ ctrRef _ (fun _ _ => rfl)
    (fun n _ => ⟨fun _ _ => trivial, by
      show some (ctrView (n + 1)) = some (ctrView n + 1)
      congr 1
      apply Fin.ext
      simp only [ctrView, Fin.val_add]
      omega⟩)
    (fun _ => rfl)

/-- The spec state a count stands for. -/
def ctrState (c : Fin 16) : StateM := flopSt [mk_bv 4 (c.val : Int)]

/-- Each step of the model is one `step` event, with no response. -/
def ctrEvents : EventMap (Fin 16) StateM Nat (List Int) where
  st := ctrState
  evs _ := [(0, [])]

/-- The environment of an output-only channel: no response. -/
def ctrEnv : Theory.Env Nat (List Int) (List Int) := fun _ _ => []

/-- **The spec certificate's step on each of its 16 states**, by evaluating `interpretDesign` in the
kernel: the next state is the count plus one, the event is allowed, and it presents the count. -/
theorem ctr_interp : ∀ c : Fin 16,
    flopSt (((interpretDesign ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan [])
        (StateM.denote (ctrState c))).nextState.flops.toList.take 1).map normBV) = ctrState (c + 1)
    ∧ propBit (interpretDesign ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan [])
        (StateM.denote (ctrState c))).outputs ctrChan.allow = true
    ∧ outVals (interpretDesign ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan [])
        (StateM.denote (ctrState c))).outputs ctrChan.obsOut = [(c.val : Int)] := by
  decide +kernel

theorem sameSpec_symm {a b : RefMapSpec} (h : SameSpec a b) : SameSpec b a :=
  ⟨h.1.symm, h.2.1.symm, h.2.2.symm⟩

theorem sameSpec_trans {a b c : RefMapSpec} (h1 : SameSpec a b) (h2 : SameSpec b c) : SameSpec a c :=
  ⟨h1.1.trans h2.1, h1.2.1.trans h2.2.1, h1.2.2.trans h2.2.2⟩

/-- The toy spec's channel spec at a count, from `interpretDesign` (`resM_spec`): allowed, presents
the count, steps to the count plus one. -/
theorem ctr_spec (hA : admitsWB ctrS_designCert = true) (hside : specSideOK ctrS_designCert ctrSpec = true)
    (c : Fin 16) :
    (specOf ctrS_designCert ctrSpec).en (ctrState c) 0 = true
    ∧ (specOf ctrS_designCert ctrSpec).out (ctrState c) 0 = [(c.val : Int)]
    ∧ ∀ rs, (specOf ctrS_designCert ctrSpec).δ (ctrState c) 0 rs = ctrState (c + 1) := by
  have hσ : SpecSt ctrSpec (ctrState c) := ⟨rfl, rfl⟩
  have hres : ∀ rs, (resM ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan rs) (ctrState c)).denote
      = interpretDesign ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan [])
          (StateM.denote (ctrState c)) := fun rs =>
    (resM_spec hA (spec_runtime hside hσ ctrChan rs)).2.1
  have hout : ∀ rs, (resM ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan rs) (ctrState c)).outputs
      = (interpretDesign ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan [])
          (StateM.denote (ctrState c))).outputs := fun rs => congrArg RuntimeResult.outputs (hres rs)
  have hfl : ∀ rs, (resM ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan rs) (ctrState c)).nextState.flops
      = (interpretDesign ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan [])
          (StateM.denote (ctrState c))).nextState.flops := fun rs =>
    congrArg (fun r : RuntimeResult => r.nextState.flops) (hres rs)
  obtain ⟨h1, h2, h3⟩ := ctr_interp c
  refine ⟨?_, ?_, fun rs => ?_⟩
  · show propBit (resM ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan []) (ctrState c)).outputs
      ctrChan.allow = true
    rw [hout]; exact h2
  · show outVals (resM ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan []) (ctrState c)).outputs
      ctrChan.obsOut = _
    rw [hout]; exact h3
  · show flopSt (((resM ctrS_designCert (edgesAll ctrS_designCert) (specIn [] ctrChan rs)
      (ctrState c)).nextState.flops.toList.take 1).map normBV) = _
    rw [hfl]; exact h1

/-- **The model refines the toy spec** (`hP` of `fast_rtl_streams`), given the spec facts' verdict
(for `admitsWB` and the spec's side condition), on any map of the same spec. -/
theorem ctr_refines {spF : RefMapSpec} (hF : SpecFactsPass ctrS_designCert spF) (hff : SameSpec ctrSpec spF)
    (r : Fin 16) : (ctrRef.exec ctrEvents r).Refines (specOf ctrS_designCert spF) := by
  have hA : admitsWB ctrS_designCert = true := by obtain ⟨_, _, _, hA, _⟩ := hF; exact hA
  have hside := (specFacts_pass hF (sameSpec_symm hff)).1
  rw [← specOf_same hff]
  refine IsaRef.exec_refines ctrRef ctrEvents (fun _ => True) (fun c _ _ c' hs => ?_) trivial
  have hc' : c' = c + 1 := (Option.some.inj hs).symm
  subst hc'
  obtain ⟨hen, -, hδ⟩ := ctr_spec hA hside c
  exact ⟨trivial, ⟨hen, trivial⟩, (hδ []).symm⟩

/-- Every event of a run is an event of one of its cycles. -/
theorem mem_upTo {S C R : Type} {X : Theory.Exec S C R} {e : Theory.Ev C R} :
    ∀ n, e ∈ X.upTo n → ∃ k, e ∈ X.evs k
  | 0, h => by simp [Theory.Exec.upTo] at h
  | n + 1, h => by
    simp only [Theory.Exec.upTo, List.mem_append] at h
    rcases h with h | h
    · exact mem_upTo n h
    · split at h
      · exact ⟨n, h⟩
      · simp at h

/-- Events with no response obey the environment that gives none. -/
theorem obeys_ctrEnv {S O : Type} {sp : Theory.Spec S Nat O (List Int)} :
    ∀ (u : List (Theory.Ev Nat (List Int))) (s : S) (E : Theory.Env Nat O (List Int)),
      (∀ x h, E x h = []) → (∀ e ∈ u, e.2 = []) → sp.Obeys E s u
  | [], _, _, _, _ => trivial
  | (c, r) :: u, s, E, hE, hu => by
    refine ⟨by rw [hE]; exact hu (c, r) (List.mem_cons_self ..), obeys_ctrEnv u _ _ ?_ ?_⟩
    · intro x h; simp only [Theory.Env.push]; split <;> exact hE _ _
    · exact fun e he => hu e (List.mem_cons_of_mem _ he)

/-- The model's run obeys `ctrEnv` (its environment hypothesis). -/
theorem ctr_obeys {DS : DesignCert} {spF : RefMapSpec} (r : Fin 16) :
    (ctrRef.exec ctrEvents r).Obeys (specOf DS spF) ctrEnv := by
  intro n
  refine obeys_ctrEnv _ _ _ (fun _ _ => rfl) (fun e he => ?_)
  obtain ⟨k, hk⟩ := mem_upTo n he
  simp only [IsaRef.exec, runExec, ctrEvents] at hk
  split at hk
  · simp only [List.mem_singleton] at hk; rw [hk]
  · simp at hk

/-- A map whose `init` line starts the count at 0 starts the design in the model's start state. -/
theorem ctr_start {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI ctrS_designCert sp s0) (hfa : SameSpec ctrSpec sp)
    (hinit : sp.init = [.cnst 0])
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n) :
    ctrState 0 = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0) := by
  obtain ⟨-, hFD, hd⟩ := checked_parts hD hins
  obtain ⟨hI, -, hN⟩ := hFD.base ((good_ref hd _).mpr (hg _))
  rw [← hd]
  have hLS : sp.LS = ctrSpec.LS := hfa.2.2.symm
  obtain ⟨b, hb, hbv⟩ := hI 0 (.cnst 0) (by rw [hinit]; rfl)
  have hN0 : SpecNorm sp (ctrState 0) := ⟨⟨rfl, by rw [hLS]; rfl⟩, rfl⟩
  refine (specNorm_ext hN hN0 (fun k hk => ?_)).symm
  rw [hLS] at hk
  have hk0 : k = 0 := by simp [ctrSpec] at hk; omega
  subst hk0
  exact ⟨b, mk_bv 4 0, hb, rfl, by rw [hbv]; rfl⟩

/-- **The toy instance of `LIFT.fast_rtl_streams`.** For every design `DI` that passes the
refinement-map check against the toy spec (`hD`, with a map of the same spec whose `init` line
starts the count at 0), with the toy spec's facts checked (`hF`): on any inputs that meet the map's
assumptions, with a design that answers no response (`hED`), the toy engine's stream on `step` and
the design's agree on the common prefix, at any step count and cycle count. The model's
refinement, its environment and the start are proved here; the engine's contract is
`ctrEngine_sound`. -/
theorem rtl_streams {sfF wfF : Nat} {spF : RefMapSpec}
    (hF : SpecFactsChecked sfF wfF ctrS_designCert spF) (hff : SameSpec ctrSpec spF)
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI ctrS_designCert sp s0) (hfa : SameSpec ctrSpec sp)
    (hinit : sp.init = [.cnst 0])
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins ctrEnv)
    (img : HDLProof.Run.Image) (tohost : Option Nat) :
    ∀ n m, Theory.PrefixAgree
      ((ctrEngine.exec ctrEvents (ctrEngine.load img tohost)).stream (specOf ctrS_designCert spF) 0 n)
      (implStreamR DI sp (StateM.denote s0) ins 0 m) := by
  intro n m
  exact fast_rtl_streams ctrEngine_sound img tohost trivial hF ctrEvents
    (ctr_refines hF.passes hff _) hD (sameSpec_trans (sameSpec_symm hff) hfa) hins hg
    (ctr_start hD hfa hinit hins hg) (ctr_obeys _) hED n m 0

end LIFT.RTLTheoremTest
