/-
# The `fp` route's encoded engine

`fpStep` (`Run/Backend`) is the `fp` route on runtime states: every step converts the state to the
residual's (`Ckpt.save`, `CkptStateM.toStateM`), checks the whole runtime policy, encodes it, runs
the residual, decodes the whole result and turns it back into a runtime state. A run pays all of
that every cycle. `fpEncEngine` keeps the residual's own state value between steps, as
`dcert2_memroute`'s fast loop does (`Projection/MemRunFast`):

* the state stays encoded: a step's result value holds, as its state part, the encoding of the
  next state (`next_from_parts`, from the codec's canonicity), so the next step runs on it and
  only the outputs are decoded;
* the policy check is its size half: every step's result passes the state half
  (`runMemSimWF_correct` gives `stateFullOKB`), so the check is the input, flop-bound and edge
  checks (`runtimeFullOKB_after`), which depend only on sizes; the engine computes them once for
  the sizes a driver uses (`maxInput D` inputs, one edge per clock) and checks a state that is
  not known to pass (a loaded one that does not) in full;
* the runtime state is built only when a driver asks for it (`view`: checkpoints, compaction,
  lockstep);
* with `tree` (the knob `fpmem:tree`, or `fpmem:auto` on a design the screen picks), the state's
  memory images are balanced trees (`MemImage`'s `encMemImg` with `tree := true`): `load` builds
  them from the chains of the loaded state, after the whole-table check (`StateM.toTrees?`), and a
  read or a write then walks `log2 depth` levels instead of checking the whole table. The
  residual is the same program; the memory primitives take both encodings.

`fpEncEngine_agree`: the engine agrees with `interpretDesign` (`EngineAgree`), with chains or
trees. A step is exactly `interpretDesign`'s step on the state its value stands for; only `load`
goes through a checkpoint, so a loaded state agrees with the one given below every memory's
depth, as `fpStep`'s does.

`fpMemChoice D m` is the knob's rule (`fpmem:auto|tree|chain`): `auto` takes trees when the RAM
words today's whole-table check visits per cycle (`ramGateWords`) are at least 10 per certificate
node, the static screen of the study in `Projection/README_memory_images.md`.

Mathlib-free.
-/
import HDLProof.Run.Sound
import LeanSemanticPrimitives.Projection.MemRunFast
import LeanSemanticPrimitives.Compiler.Moore

namespace HDLProof
namespace Run

open Compiler Projection Projection.MemProjection Projection.HwMem
open Projection.CkptResume (StateAgree WordsFit restore_save_agree wordsFit_step wordsFit_restore
  mems_size_step)

/-- The `fp` route's encoded state: the residual's state value (`StateM.encStateM` of a state), and
whether that state is known to pass the state half of the runtime check (`stateFullOKB`). -/
structure FpEncState where
  sv : Val
  ok : Bool

/-- The policy check of a step: its size half when the state is known to pass the state half
(`q.ok`) and the flop bound holds at the design's flop count (`fbOK`), with the input and edge
halves taken from `inOK` / `eOK` when the sizes are the ones they were computed for; else the whole
check on the decoded state. -/
def fpEncPass (D : DesignCert) (inN : Nat) (inOK : Bool) (eN : Nat) (eOK fbOK : Bool)
    (e : ClockEdges) (i : RuntimeInput) (q : FpEncState) : Bool :=
  if q.ok && fbOK then
    (if i.size = inN then inOK else inputOKB D i.size) && (if e.size = eN then eOK else edgesOKB D e)
  else
    match StateM.decStateM q.sv with
    | some st => runtimeFullOKB D i st e
    | none => false

/-- One step on the encoded state: the residual on the value, the next state's value kept, the
outputs decoded. -/
def fpEncCore (sim : MemSimulator) (sh : Option (Program × Nat)) (e : ClockEdges) (i : RuntimeInput)
    (q : FpEncState) : Except (String × FpEncState) (Array BV × FpEncState) :=
  match ShareTails.stepEnc sim sh e i q.sv with
  | none => .error ("fp: the residual gave no value", q)
  | some v =>
    match MemRunFast.resultParts v with
    | none => .error ("fp: the residual gave no value", q)
    | some (sp, op) =>
      match decBVs op with
      | none => .error ("fp: the residual gave no value", q)
      | some os => .ok (os, { sv := sp, ok := true })

/-- The runtime state the encoded engine's state stands for (the engine's `view`). -/
def fpEncView (q : FpEncState) : RuntimeState :=
  match StateM.decStateM q.sv with
  | some st => st.denote
  | none => { flops := #[], mems := #[] }

/-- A loaded state's value: the encoding of `st`, with its memory images as trees when `tree`
(built from the chains, each after the whole-table check: `StateM.toTrees?`; a state it refuses
stays chains, whose primitives then refuse it at its first access). -/
def fpEncLoadVal (tree : Bool) (st : StateM) : Val :=
  let sv := StateM.encStateM st
  if tree then (StateM.toTrees? sv).getD sv else sv

/-- The `fp` engine on the residual's own state (module header); `tree`: memory images as trees. -/
def fpEncEngine (D : DesignCert) (sim : MemSimulator) (sh : Option (Program × Nat))
    (tree : Bool := false) : Engine FpEncState :=
  -- the input and edge halves of the check depend on sizes only: once, for the sizes drivers use
  let inN := maxInput D
  let inOK := inputOKB D inN
  let eN := D.clocks.size
  let eOK := edgesOKB D (Array.replicate eN true)
  let fbOK := flopBoundOKB D D.flops.size
  { name := "fp"
    load := fun s =>
      let st := CkptStateM.toStateM (Ckpt.save D 0 0 #[] s)
      { sv := fpEncLoadVal tree st, ok := stateFullOKB D st }
    step := fun e i q =>
      if fpEncPass D inN inOK eN eOK fbOK e i q then fpEncCore sim sh e i q
      else .error ("fp: the runtime policy refuses the state, the input or the edge vector", q)
    view := fpEncView }

/-- The flop-bound check only asks that each source's flop index be below `n`. -/
theorem flopBoundOKB_mono {D : DesignCert} {n m : Nat} (h : flopBoundOKB D n = true) (hle : n ≤ m) :
    flopBoundOKB D m = true := by
  unfold flopBoundOKB at h ⊢
  rw [List.all_eq_true] at h ⊢
  intro sd hsd
  have h1 := h sd hsd
  rw [decide_eq_true_iff] at h1 ⊢
  cases sd <;> first | exact Nat.lt_of_lt_of_le h1 hle | trivial

/-- A state that passes the state half has at least the design's flops. -/
theorem flops_le_of_stateFull {D : DesignCert} {st : StateM} (h : stateFullOKB D st = true) :
    D.flops.size ≤ st.flops.size := by
  unfold stateFullOKB stateOKB at h
  simp only [Bool.and_eq_true, decide_eq_true_eq] at h
  exact h.1.1

/-- The encoded engine's invariant: its value encodes a state, which passes the state half of the
check when the flag says so. -/
def FpEncInv (D : DesignCert) (q : FpEncState) : Prop :=
  ∃ st, q.sv = StateM.encStateM st ∧ (q.ok = true → stateFullOKB D st = true)

theorem fpEnc_view {D : DesignCert} {sim : MemSimulator} {sh : Option (Program × Nat)}
    {tree : Bool} {q : FpEncState} {st : StateM} (h : q.sv = StateM.encStateM st) :
    (fpEncEngine D sim sh tree).view q = st.denote := by
  show fpEncView q = _
  unfold fpEncView
  rw [h, StateM.decStateM_encStateM]

/-- The state a checkpoint gives has its memory images as chains. -/
theorem toStateM_chains (c : Ckpt.Ckpt) : ∀ m ∈ (CkptStateM.toStateM c).mems, m.tree = false := by
  intro m hm
  simp only [CkptStateM.toStateM, Array.mem_map] at hm
  obtain ⟨mc, -, rfl⟩ := hm
  rfl

/-- What a load builds: the encoding of the checkpoint's state, with its images as trees when
`tree` (`toTrees?` accepts every chain a checkpoint gives). -/
theorem fpEncLoadVal_eq (tree : Bool) (c : Ckpt.Ckpt) :
    fpEncLoadVal tree (CkptStateM.toStateM c)
      = StateM.encStateM (if tree then (CkptStateM.toStateM c).withTrees else CkptStateM.toStateM c) := by
  unfold fpEncLoadVal
  cases tree
  · rfl
  · simp only [ite_true]
    rw [StateM.toTrees?_encStateM _ (toStateM_chains c)]
    rfl

/-- Trees or chains, the state check reads the same words. -/
theorem stateFullOKB_withTrees (D : DesignCert) (st : StateM) :
    stateFullOKB D st.withTrees = stateFullOKB D st := by
  simp only [stateFullOKB, stateOKB, flopShapeOKB, StateM.withTrees, Array.getElem?_map]
  congr 2
  congr 1
  funext idx
  cases D.memories[idx]? <;> cases st.mems[idx]? <;> rfl

/-- The state a load builds stands for the restored checkpoint of the state given. -/
theorem fpEnc_load_view {D : DesignCert} {sim : MemSimulator} {sh : Option (Program × Nat)}
    {tree : Bool} (hdepth : MemAddr.depthError D = none) (s : RuntimeState) :
    (fpEncEngine D sim sh tree).view ((fpEncEngine D sim sh tree).load s)
      = Ckpt.restore (Ckpt.save D 0 0 #[] s) := by
  rw [fpEnc_view (fpEncLoadVal_eq tree (Ckpt.save D 0 0 #[] s))]
  cases tree
  · exact CkptStateM.toStateM_denote _ (save_depths hdepth 0 0 #[] s)
  · simp only [ite_true, StateM.denote_withTrees]
    exact CkptStateM.toStateM_denote _ (save_depths hdepth 0 0 #[] s)

/-- **The encoded `fp` engine agrees with `interpretDesign`**, for the residual of `D` (fused,
plain writes admitted), with or without its tails shared, with its memory images as chains or
as trees. -/
theorem fpEncEngine_agree {D : DesignCert} {R : Program} {sf wf : Nat} {sim : MemSimulator}
    {sh : Option (Program × Nat)} {tree : Bool}
    (hsem : Direct.DesignSemWF D) (hdepth : MemAddr.depthError D = none)
    (hroot : Ckpt.imgRootError D = none) (hword : Ckpt.wordError D = none)
    (hproj : MemFused.projectMemFDesignAt sf wf D = .ok R) (hsim : mkMemSimOfW D R = some sim)
    (hsh : sh = ShareTails.shareSim sim ∨ sh = none) :
    EngineAgree D (fpEncEngine D sim sh tree) (FpEncInv D) := by
  obtain ⟨hd, hp, hchk0, -⟩ := mkMemSimOfW_parts hsim
  have hchk : Hw.checkResidual sim.prog = some sim.bound := by rw [hp]; exact hchk0
  have hw : MemFused.MemSimWFAtWF sf wf sim := MemFused.mkMemSimOfW_wfF hproj hsim
  -- the load, through a checkpoint
  have hload : ∀ s, Fits D s → FpEncInv D ((fpEncEngine D sim sh tree).load s) ∧
      Fits D ((fpEncEngine D sim sh tree).view ((fpEncEngine D sim sh tree).load s)) ∧
      StateAgree D ((fpEncEngine D sim sh tree).view ((fpEncEngine D sim sh tree).load s)) s := by
    intro s hfit
    rw [fpEnc_load_view hdepth s]
    have hinv : FpEncInv D ((fpEncEngine D sim sh tree).load s) := by
      refine ⟨_, fpEncLoadVal_eq tree (Ckpt.save D 0 0 #[] s), fun h => ?_⟩
      cases tree
      · exact h
      · rw [if_pos rfl, stateFullOKB_withTrees]; exact h
    refine ⟨hinv, ⟨?_, ?_⟩, restore_save_agree 0 0 #[] hfit.1 hfit.2⟩
    · simp [Ckpt.restore, Ckpt.save]
    · exact wordsFit_restore (Ckpt.validate_save D 0 0 #[] s hroot hword)
  refine ⟨hload, fun _ s _ hs => hload s hs, ?_, fun pk hpk => by cases hpk⟩
  -- a step
  intro q hq hfit e i o q' hs
  obtain ⟨st, hsv, hok⟩ := hq
  have hview : (fpEncEngine D sim sh tree).view q = st.denote := fpEnc_view hsv
  -- the policy passed
  have hpass : fpEncPass D (maxInput D) (inputOKB D (maxInput D)) D.clocks.size
      (edgesOKB D (Array.replicate D.clocks.size true)) (flopBoundOKB D D.flops.size) e i q = true →
      runtimeFullOKB D i st e = true := by
    intro hpb
    unfold fpEncPass at hpb
    by_cases hf : (q.ok && flopBoundOKB D D.flops.size) = true
    · rw [ite_eq_left hf] at hpb
      simp only [Bool.and_eq_true] at hf
      have hfull := hok hf.1
      rw [MemRunFast.runtimeFullOKB_after hfull]
      have hfb := flopBoundOKB_mono hf.2 (flops_le_of_stateFull hfull)
      have hin : (if i.size = maxInput D then inputOKB D (maxInput D) else inputOKB D i.size)
          = inputOKB D i.size := by
        split
        · rename_i h; rw [h]
        · rfl
      have hed : (if e.size = D.clocks.size then edgesOKB D (Array.replicate D.clocks.size true)
            else edgesOKB D e) = edgesOKB D e := by
        split
        · rename_i h; exact MemRunFast.edgesOKB_size D (by simp [h])
        · rfl
      rw [hin, hed] at hpb
      simp only [Bool.and_eq_true] at hpb ⊢
      exact ⟨⟨hpb.1, hfb⟩, hpb.2⟩
    · rw [ite_eq_right hf, hsv, StateM.decStateM_encStateM] at hpb
      exact hpb
  -- the step
  have hs' : (if fpEncPass D (maxInput D) (inputOKB D (maxInput D)) D.clocks.size
        (edgesOKB D (Array.replicate D.clocks.size true)) (flopBoundOKB D D.flops.size) e i q
      then fpEncCore sim sh e i q
      else .error ("fp: the runtime policy refuses the state, the input or the edge vector", q))
      = .ok (o, q') := hs
  split at hs'
  · rename_i hpb
    have hR := hpass hpb
    have hR' : runtimeFullOKB sim.design i st e = true := by rw [hd]; exact hR
    obtain ⟨r, hrun, hden, hfullr⟩ := MemFused.runMemSimWF_correct hw hR'
    have henc : ShareTails.stepEnc sim sh e i q.sv = MemRunFast.runMemSimEnc sim e i q.sv := by
      rcases hsh with rfl | rfl
      · exact ShareTails.stepEnc_eq hchk e i q.sv
      · rfl
    unfold fpEncCore at hs'
    rw [henc] at hs'
    cases hv : MemRunFast.runMemSimEnc sim e i q.sv with
    | none => rw [hv] at hs'; cases hs'
    | some v =>
      rw [hv] at hs'
      dsimp only at hs'
      cases hparts : MemRunFast.resultParts v with
      | none => rw [hparts] at hs'; cases hs'
      | some pr =>
        obtain ⟨sp, op⟩ := pr
        rw [hparts] at hs'
        dsimp only at hs'
        cases hos : decBVs op with
        | none => rw [hos] at hs'; cases hs'
        | some os =>
          rw [hos] at hs'
          simp only [Except.ok.injEq, Prod.mk.injEq] at hs'
          obtain ⟨rfl, rfl⟩ := hs'
          rw [hsv] at hv
          obtain ⟨hsp, hop⟩ := MemRunFast.next_from_parts hv hparts hrun
          rw [hos, Option.some.injEq] at hop
          subst hop
          have hview' : (fpEncEngine D sim sh tree).view { sv := sp, ok := true } = r.nextState.denote :=
            fpEnc_view hsp
          have hr : interpretDesign D e i st.denote = r.denote := by rw [hden, hd]
          refine ⟨⟨r.nextState, hsp, fun _ => by rw [← hd]; exact hfullr⟩, ?_⟩
          rw [hview, hview']
          rw [hview] at hfit
          refine ⟨?_, ?_, ?_⟩
          · show r.outputs = (interpretDesign D e i st.denote).outputs
            rw [hr]; rfl
          · show StateAgree D r.nextState.denote (interpretDesign D e i st.denote).nextState
            rw [hr]; exact StateAgree.refl' D _
          · show Fits D r.nextState.denote
            have hn : r.nextState.denote = (interpretDesign D e i st.denote).nextState := by
              rw [hr]; rfl
            rw [hn]
            exact ⟨mems_size_step e, wordsFit_step hsem hroot hword hfit.2 e⟩
  · cases hs'

/-! ## Moore peeks

`fp` has no evaluation of the outputs alone. For a Moore design in a closed loop (`Run/Loop`), its
peek is the evaluation of the design's output cone (`Compiler/Moore`'s `coneOutputs`) on the
runtime state the engine's state stands for: one decode of the state and the cone, not a residual
step. -/

/-- A peek that hands its state back and gives `interpretDesign`'s outputs keeps an engine in
agreement. -/
theorem EngineAgree.withPeek {σ : Type} {D : DesignCert} {E : Engine σ} {Inv : σ → Prop}
    {pk : ClockEdges → RuntimeInput → σ → Except (String × σ) (Array BV × σ)}
    (h : EngineAgree D E Inv)
    (hpk : ∀ q, Inv q → Fits D (E.view q) → ∀ e i o q', pk e i q = .ok (o, q') →
      q' = q ∧ o = (interpretDesign D e i (E.view q)).outputs) :
    EngineAgree D (E.withPeek pk) Inv where
  load := h.load
  reload := h.reload
  step := h.step
  peek pk' hp q hq hfit e i o q' hs := by
    simp only [Engine.withPeek, Option.some.injEq] at hp
    subst hp
    obtain ⟨rfl, ho⟩ := hpk q hq hfit e i o q' hs
    exact ⟨hq, ho, rfl⟩

/-- The sizes the encoded engine's policy check is computed for once (`fpEncEngine`'s): the input
count, and whether the inputs, the edges and the flop bound pass at those sizes. -/
def fpEncSizes (D : DesignCert) : Nat × Bool × Bool × Bool :=
  (maxInput D, inputOKB D (maxInput D), edgesOKB D (Array.replicate D.clocks.size true),
    flopBoundOKB D D.flops.size)

/-- The encoded engine's Moore peek: its step's policy check (`fpEncPass`, on the sizes computed on
the first peek), then the output cone's outputs (`p`: the cone's plan) on the state it stands
for. -/
def fpEncMoorePeek (D : DesignCert) (p : Moore.ConePlan) (sz : Thunk (Nat × Bool × Bool × Bool)) :
    ClockEdges → RuntimeInput → FpEncState → Except (String × FpEncState) (Array BV × FpEncState) :=
  fun e i q =>
    let (inN, inOK, eOK, fbOK) := sz.get
    if fpEncPass D inN inOK D.clocks.size eOK fbOK e i q then
      .ok (Moore.coneOutputs D p i (fpEncView q), q)
    else .error ("fp: the runtime policy refuses the state, the input or the edge vector", q)

/-- `loop:full`'s Moore peek: the output cone's outputs. It checks nothing: that step's policy
check converts the whole state, which is what the peek saves; a refusal comes from the step. -/
def fpFullMoorePeek (D : DesignCert) (p : Moore.ConePlan) :=
  moorePeekOf (fun _ _ _ => none) D p

theorem fpEncMoorePeek_ok {D : DesignCert} {sz : Thunk (Nat × Bool × Bool × Bool)}
    {e : ClockEdges} {i : RuntimeInput} {q q' : FpEncState} {o : Array BV}
    (h : fpEncMoorePeek D (Moore.conePlan D) sz e i q = .ok (o, q')) :
    q' = q ∧ o = (interpretDesign D e i (fpEncView q)).outputs := by
  unfold fpEncMoorePeek at h
  dsimp only at h
  split at h
  · simp only [Except.ok.injEq, Prod.mk.injEq] at h
    rw [← Moore.coneOutputs_eq D e i _]
    exact ⟨h.2.symm, h.1.symm⟩
  · cases h

/-- The `fp` engines with their Moore peeks agree with `interpretDesign`, as without them. -/
theorem fpEncEngine_moore_agree {D : DesignCert} {R : Program} {sf wf : Nat} {sim : MemSimulator}
    {sh : Option (Program × Nat)} {tree : Bool}
    (hsem : Direct.DesignSemWF D) (hdepth : MemAddr.depthError D = none)
    (hroot : Ckpt.imgRootError D = none) (hword : Ckpt.wordError D = none)
    (hproj : MemFused.projectMemFDesignAt sf wf D = .ok R) (hsim : mkMemSimOfW D R = some sim)
    (hsh : sh = ShareTails.shareSim sim ∨ sh = none) :
    EngineAgree D ((fpEncEngine D sim sh tree).withPeek
      (fpEncMoorePeek D (Moore.conePlan D) (Thunk.mk fun _ => fpEncSizes D))) (FpEncInv D) :=
  (fpEncEngine_agree hsem hdepth hroot hword hproj hsim hsh).withPeek
    fun _ _ _ _ _ _ _ hs => fpEncMoorePeek_ok hs

theorem fpFull_moore_agree {D : DesignCert} {step : ClockEdges → RuntimeInput → RuntimeState →
    Except String RuntimeResult} {name : String} (h : StepAgree D step) :
    EngineAgree D ((Engine.ofStep name step).withPeek (fpFullMoorePeek D (Moore.conePlan D)))
      (fun _ => True) :=
  (ofStep_engineAgree h).withPeek fun _ _ _ _ _ _ _ hs => moorePeekOf_ok hs

/-! ## Trees or chains: `fpmem:auto`'s static screen

The study (`Projection/README_memory_images.md`) measured that a word today's whole-table check
visits costs about 13 ns, and a residual node about 1 to 3 us a cycle. So the RAM words the
check visits per cycle, over the certificate's nodes, predict the share of a cycle that trees
remove: from about 10 words per node, a tenth of the cycle or more. Only RAM words count: a ROM
(a `memConst` source) stays a chain, so its reads gain nothing. -/

/-- The RAM a memory operand at `slot` reads: its first operand followed through writes and loads
to the source; `some idx` for `memImg idx` (a state memory), `none` for a ROM or anything else.
`fuel` bounds the walk. -/
def ramOf (D : DesignCert) : Nat → Nat → Option Nat
  | 0, _ => none
  | fuel + 1, slot =>
    if slot < D.sources.size then
      match D.sources[slot]? with
      | some (.memImg idx _ _) => some idx
      | _ => none
    else
      match D.nodes[slot - D.sources.size]? with
      | some c =>
        match c.op with
        | .Op_MemWrite | .Op_MemWriteBE _ | .Op_MemLoad _ =>
          match c.deps[0]? with
          | some d => ramOf D fuel d
          | none => none
        | _ => none
      | none => none

/-- The RAM words today's whole-table check visits per cycle: each read, plain write and
byte-enabled write adds the depth of the RAM it reaches. -/
def ramGateWords (D : DesignCert) : Nat :=
  D.nodes.foldl (fun acc c =>
    match c.op with
    | .Op_MemRead | .Op_MemWrite | .Op_MemWriteBE _ =>
      match c.deps[0]? >>= ramOf D (D.nodes.size + 1) >>= fun idx => D.memories[idx]? with
      | some md => acc + md.depth
      | none => acc
    | _ => acc) 0

/-- How fp keeps its state's memory images (the knob `fpmem:`). -/
inductive FpMem where
  /-- the static screen decides (`fpMemChoice`); the default -/
  | auto
  /-- balanced trees: a read or a write walks `log2 depth` levels (`Projection/MemTree`) -/
  | tree
  /-- cons chains, as before the knob: every access checks the whole table first -/
  | chain
deriving BEq, Inhabited, Repr

/-- `x / y` with two decimals, for a note. -/
def ratio2 (x y : Nat) : String :=
  if y = 0 then "inf" else
  let c := (x * 100 + y / 2) / y
  let f := c % 100
  s!"{c / 100}.{if f < 10 then "0" else ""}{f}"

/-- Trees or chains for design `D`, and the note that says which and why. -/
def fpMemChoice (D : DesignCert) : FpMem → Bool × String
  | .tree => (true, "fp memory images: trees (fpmem:tree)")
  | .chain => (false, "fp memory images: chains (fpmem:chain)")
  | .auto =>
    let g := ramGateWords D
    let n := D.nodes.size
    let tree := g > 0 && g ≥ 10 * n
    (tree, s!"fp memory images: {if tree then "trees" else "chains"} (fpmem:auto: {g} RAM words \
      checked per cycle over {n} nodes = {ratio2 g n} per node, {if tree then "at least" else "under"} 10)")

end Run
end HDLProof

#audit_axioms HDLProof.Run.fpEncEngine_agree
#audit_axioms HDLProof.Run.fpEncEngine_moore_agree
#audit_axioms HDLProof.Run.fpFull_moore_agree
