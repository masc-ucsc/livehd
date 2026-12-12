/-
`Check.ProdRef` -- a wired product of spec certificates refines an end-spec certificate
(the AXI plan's X2, decision 1: the end-spec link, option (a)).

`Check.refmap_wireN` turns the verdicts of N wired leaves into a refinement of
`Theory.Spec.prodN` of their spec certificates' channel specs. This file checks, once, that that
product refines one more spec certificate, the end spec E, so the system theorem follows by
vertical composition (`Theory.Exec.mapG_refines`).

The product (`ProdSpec`): N component spec certificates (`CompS`: channels, input widths, shape,
initial values), and a table of product channels (`PEnt`), each a component's channel alone or a
wire between two components whose consumer takes `wireF srcs` of the producer's presented words
and response (the table `refmap_wireN`'s schedule gives, `schedEnts`). The link to E:
- the map: a GLUE certificate, a combinational design (no flops, no memories) whose inputs are
  the components' flops in order and whose outputs give E's flops (`alpha`) and an invariant bit
  (`inv`): `piOf`, `P1Of`;
- the decoding: per product channel, a list of E events (`DecE`): E's channel, its response words
  and the words it must present, each read from the product event's presented words (`.obs`) and
  response words (`.resp`, `.gated`), as `wireF` reads them: `decOf`, `obOf`;
- the guard: per product channel, bounds on its response words that the environment keeps
  (`rok`: response word j is below b), the only events the refinement covers: `GOf`.

The check (`runProdRefOf`) builds, per product channel, one symbolic step from a FREE product
state (every component's flops free, of the declared widths) with FREE response words, and asks
the solver to refute, assuming the invariant bit, the channel's allow bit and the response bounds:
- `pres`: the invariant bit fails after the event;
- `allow m`: E's m-th event is not allowed in E's state reached so far;
- `obs m`: it does not present its declared words;
- `comm g`: E's flops in group g, after E's events, are not the map's flops after the event.
A base obligation: from any state whose components' `init` constants hold, the invariant bit holds
and the map's state meets E's `init` constants.

`runProdRefOf_sound`: if the check passes, `ProdRefFacts` hold, and so (`ProdRefFacts.toRef`)
`Theory.SpecRefinesOG (prodSpec DSs ps) (specOf DE ps.E.rm) (P1Of ...) (GOf ps)`: a guarded
refinement with outputs. Mathlib-free.
-/
import HDLProof.Check.SpecFacts
import HDLProof.Check.RefMapWireN
import HDLProof.Theory.Hide

open Projection
namespace HDLProof.Check
open HDLProof.Sym HDLProof.Kit Std.Tactic.BVDecide Projection.MemProjection Projection.Hw
  Projection.HwMem Compiler

/-! ## The product, the map, the end spec's events -/

/-- A spec certificate's record in a product: what `specOf` reads, and its initial values. -/
structure CompS where
  chans   : List ChanS
  specInW : List Nat
  LS      : Shape
  fuelS   : Nat
  init    : List InitE := []
  deriving Repr

instance : Inhabited CompS := ⟨⟨[], [], ⟨[], []⟩, 0, []⟩⟩

/-- The record as a `RefMapSpec` (no map, no slots): the form `specOf` takes. -/
def CompS.rm (c : CompS) : RefMapSpec :=
  { inv := { conjs := [], fuel := 0, inW := [], L := c.LS }, alpha := [], init := c.init,
    chans := c.chans, slots := [], groups := [], fuelS := c.fuelS, specInW := c.specInW, LS := c.LS }

/-- A product channel: component `i`'s channel `c` alone, or a wire from component `i`'s channel `c`
to component `j`'s channel `d`, the consumer's response being `wireF srcs` of the producer's
presented words and response. -/
inductive PEnt where
  | solo (i c : Nat)
  | wire (i c j d : Nat) (srcs : List WSrc)
  deriving Repr, Inhabited, DecidableEq

def PEnt.pd : PEnt → Theory.PDesc Nat (List Int) (List Int)
  | .solo i c => .solo i c
  | .wire i c j d srcs => .wire i c j d (wireF srcs)

/-- One end-spec event of a product event: E's channel, its response words and the words it must
present, read from the product event's presented words and response (`wireF`). -/
structure DecE where
  chan : Nat
  resp : List WSrc := []
  obs  : List WSrc := []
  deriving Repr, Inhabited, DecidableEq

/-- The product and its link to the end spec. -/
structure ProdSpec where
  comps  : List CompS
  ents   : List PEnt
  /-- per product channel: its E events (none: a stutter of E) -/
  dec    : List (List DecE)
  /-- per product channel: response word `j` is below `b` (an environment assumption) -/
  rok    : List (List (Nat × Nat)) := []
  E      : CompS
  /-- the glue's outputs that give E's flops, one per E flop -/
  alpha  : List Nat
  /-- the glue's invariant output -/
  inv    : PropSpec
  /-- E's flops checked together in one end-state obligation (each flop exactly once) -/
  groups : List (List Nat)
  fuelG  : Nat
  deriving Repr

section
variable (DSs : List DesignCert) (DE DG : DesignCert) (ps : ProdSpec)

/-- Component `i`'s channel spec. -/
noncomputable def compSpec (i : Nat) : Theory.Spec StateM Nat (List Int) (List Int) :=
  specOf (DSs.getD i default) (ps.comps.getD i default).rm

/-- The product's channels. -/
def pdOf (k : Nat) : Option (Theory.PDesc Nat (List Int) (List Int)) := (ps.ents[k]?).map PEnt.pd

/-- **The wired product of the components' spec certificates.** -/
noncomputable def prodSpec : Theory.Spec (Nat → StateM) Nat (List Int) (List Int) :=
  Theory.Spec.prodN (compSpec DSs ps) (pdOf ps)

/-- The glue's input: the components' flops, component by component. -/
def glueIn (N : Nat) (σ : Nat → StateM) : RuntimeInput :=
  ((List.range N).flatMap fun i => (σ i).flops.toList).toArray

/-- The glue's state: it has no flops and no memories. -/
def glueState : StateM := ⟨#[], #[]⟩

noncomputable def glueOuts (σ : Nat → StateM) : Array BV :=
  (resM DG (edgesAll DG) (glueIn ps.comps.length σ) glueState).outputs

/-- **The map**: E's state, the glue's `alpha` outputs on the product state, normalized. -/
noncomputable def piOf (σ : Nat → StateM) : StateM := flopSt (outsVals (glueOuts DG ps σ) ps.alpha)

/-- The product state's invariant: every component state is of its declared shape and normalized,
and the glue's invariant output holds. -/
def P1Of (σ : Nat → StateM) : Prop :=
  (∀ i, i < ps.comps.length → SpecNorm (ps.comps.getD i default).rm (σ i))
    ∧ propBit (glueOuts DG ps σ) ps.inv = true

/-- The response bounds hold. -/
def RokOK (bs : List (Nat × Nat)) (r : List Int) : Prop :=
  ∀ jb ∈ bs, 0 ≤ r.getD jb.1 0 ∧ r.getD jb.1 0 < jb.2

/-- **The guard**: the events whose responses keep their channel's bounds. -/
def GOf (k : Nat) (r : List Int) : Prop := RokOK (ps.rok.getD k []) r

/-- E's events of a product event. -/
noncomputable def decOf (σ : Nat → StateM) (e : Theory.Ev Nat (List Int)) : List (Theory.Ev Nat (List Int)) :=
  (ps.dec.getD e.1 []).map fun d => (d.chan, wireF d.resp ((prodSpec DSs ps).out σ e.1) e.2)

/-- What E's events of a product event present and receive. -/
def obOf (k : Nat) (o r : List Int) : List (Nat × (List Int × List Int)) :=
  (ps.dec.getD k []).map fun d => (d.chan, (wireF d.obs o r, wireF d.resp o r))

end

/-- A state meets the constants of an `init` list. -/
def InitC (c : CompS) (s : StateM) : Prop :=
  ∀ (k : Nat) (v : Int), c.init[k]? = some (InitE.cnst v) → ∃ b, s.flops[k]? = some b ∧ bv_uint b = v

/-- **What a passed product check gives.** -/
structure ProdRefFacts (DSs : List DesignCert) (DE DG : DesignCert) (ps : ProdSpec) : Prop where
  base : ∀ σ : Nat → StateM, (∀ i, i < ps.comps.length →
      SpecNorm (ps.comps.getD i default).rm (σ i) ∧ InitC (ps.comps.getD i default) (σ i)) →
    P1Of DG ps σ ∧ InitC ps.E (piOf DG ps σ)
  step : ∀ (σ : Nat → StateM) (k : Nat) (r : List Int), P1Of DG ps σ →
    (prodSpec DSs ps).en σ k = true → GOf ps k r →
      P1Of DG ps ((prodSpec DSs ps).δ σ k r)
      ∧ (specOf DE ps.E.rm).Valid (piOf DG ps σ) (decOf DSs ps σ (k, r))
      ∧ piOf DG ps ((prodSpec DSs ps).δ σ k r) = (specOf DE ps.E.rm).run (piOf DG ps σ) (decOf DSs ps σ (k, r))
      ∧ (specOf DE ps.E.rm).annot (piOf DG ps σ) (decOf DSs ps σ (k, r))
          = obOf ps k ((prodSpec DSs ps).out σ k) r

/-- **The facts are a guarded refinement with outputs** of the end spec by the product. -/
noncomputable def ProdRefFacts.toRef {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (h : ProdRefFacts DSs DE DG ps) :
    Theory.SpecRefinesOG (prodSpec DSs ps) (specOf DE ps.E.rm) (P1Of DG ps) (GOf ps) where
  π := piOf DG ps
  dec := decOf DSs ps
  ob := obOf ps
  pres s c r hP he hg := (h.step s c r hP he hg).1
  step s c r hP he hg := ⟨(h.step s c r hP he hg).2.1, (h.step s c r hP he hg).2.2.1⟩
  outOK s c r hP he hg := (h.step s c r hP he hg).2.2.2

@[simp] theorem ProdRefFacts.toRef_π {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (h : ProdRefFacts DSs DE DG ps) : h.toRef.π = piOf DG ps := rfl

@[simp] theorem ProdRefFacts.toRef_ob {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (h : ProdRefFacts DSs DE DG ps) : h.toRef.ob = obOf ps := rfl

/-! ## Words as leaves -/

/-- Leaves denote integers modulo their widths: `bv_uint` of each is the integer, reduced. -/
def WordsRel (bs : List BV) (xs : List Int) : Prop :=
  ∀ i b, bs[i]? = some b → bv_uint b = (xs.getD i 0) % 2 ^ b.width

/-- One word of `wireF`, as a leaf: a presented word, a response word, or a gated word (a mux on the
guard word being nonzero, of two words of one width). -/
def wordS (oL rL : List Leaf) : WSrc → Option Leaf
  | .obs k => oL[k]?
  | .resp k => rL[k]?
  | .gated g a b => do
      let lg ← oL[g]?
      let la ← oL[a]?
      let lb ← rL[b]?
      if h : lb.1 = la.1 then
        some ⟨la.1, muxE (.un .not (eqConstBit lg.2 0)) la.2 (castE h lb.2)⟩
      else none

/-- `wireF` of leaves: the consumer's (or E's) response words from the producer's presented words
`oL` and response words `rL`. -/
def wireFS (oL rL : List Leaf) : List WSrc → Option (List Leaf)
  | [] => some []
  | s :: ss => do
      let l ← wordS oL rL s
      let rest ← wireFS oL rL ss
      pure (l :: rest)

theorem LeavesRel.getL {σ : Asg} {ls : List Leaf} {bs : List BV} (h : LeavesRel σ ls bs)
    {i : Nat} {l : Leaf} (hl : ls[i]? = some l) : ∃ b, bs[i]? = some b ∧ LeafRel σ l b :=
  LeavesRel.get h hl

theorem LeavesRel.len {σ : Asg} : ∀ {ls : List Leaf} {bs : List BV}, LeavesRel σ ls bs → ls.length = bs.length
  | _, _, .nil => rfl
  | _, _, .cons _ h => by simp [LeavesRel.len h]

/-- **`wireFS` is sound**: from leaves of the presented words (exact values `o`) and of the response
words (`r`, reduced), the leaves it builds denote `wireF srcs o r`, reduced. -/
theorem wireFS_sound {σ : Asg} {oL rL : List Leaf} {oB rB : List BV} {o r : List Int}
    (ho : LeavesRel σ oL oB) (hoV : oB.map bv_uint = o) (hr : LeavesRel σ rL rB) (hrW : WordsRel rB r) :
    ∀ (srcs : List WSrc) (cL : List Leaf), wireFS oL rL srcs = some cL →
      ∃ cB, LeavesRel σ cL cB ∧ WordsRel cB (wireF srcs o r)
  | [], cL, h => by
      simp only [wireFS, Option.some.injEq] at h; subst h
      exact ⟨[], .nil, fun i b hb => by simp at hb⟩
  | s :: ss, cL, h => by
      simp only [wireFS, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨l, hl, rest, hrest, rfl⟩ := h
      obtain ⟨cB, hcB, hW⟩ := wireFS_sound ho hoV hr hrW ss rest hrest
      -- the head word
      have hhead : ∃ b, LeafRel σ l b ∧ bv_uint b = ((wireF [s] o r).getD 0 0) % 2 ^ b.width := by
        cases s with
        | obs k =>
          simp only [wordS] at hl
          obtain ⟨b, hb, hlb⟩ := LeavesRel.get ho hl
          refine ⟨b, hlb, ?_⟩
          have hk : o.getD k 0 = bv_uint b := by
            rw [← hoV]; simp [List.getD_eq_getElem?_getD, List.getElem?_map, hb]
          simp only [wireF, List.map_cons, List.map_nil, List.getD_cons_zero, hk]
          rw [Int.emod_eq_of_lt (bv_uint_nonneg' b) (bv_uint_lt' b)]
        | resp k =>
          simp only [wordS] at hl
          obtain ⟨b, hb, hlb⟩ := LeavesRel.get hr hl
          refine ⟨b, hlb, ?_⟩
          simp only [wireF, List.map_cons, List.map_nil, List.getD_cons_zero]
          exact hrW k b hb
        | gated g a b =>
          simp only [wordS] at hl
          cases hg : oL[g]? with
          | none => rw [hg] at hl; simp at hl
          | some lg =>
          cases ha : oL[a]? with
          | none => rw [hg, ha] at hl; simp at hl
          | some la =>
          cases hb' : rL[b]? with
          | none => rw [hg, ha, hb'] at hl; simp at hl
          | some lb =>
          rw [hg, ha, hb'] at hl
          simp only [Option.bind_eq_bind, Option.bind_some] at hl
          split at hl
          · rename_i hw
            simp only [Option.some.injEq] at hl
            subst hl
            obtain ⟨bg, hbg, hlg⟩ := LeavesRel.get ho hg
            obtain ⟨ba, hba, hla⟩ := LeavesRel.get ho ha
            obtain ⟨bb, hbb, hlb⟩ := LeavesRel.get hr hb'
            have hog : o.getD g 0 = bv_uint bg := by
              rw [← hoV]; simp [List.getD_eq_getElem?_getD, List.getElem?_map, hbg]
            have hoa : o.getD a 0 = bv_uint ba := by
              rw [← hoV]; simp [List.getD_eq_getElem?_getD, List.getElem?_map, hba]
            have hrb := hrW b bb hbb
            have hc : bitOf ((BVExpr.un BVUnOp.not (eqConstBit lg.2 0)).eval σ) = decide (bv_uint bg ≠ 0) := by
              have h0 := bit_eqConstBit (σ := σ) (e := lg.2) (b := bg) 0 hlg.2
              simp only [BVExpr.eval_un, BVUnOp.eval] at h0 ⊢
              revert h0
              generalize (eqConstBit lg.2 0).eval σ = x
              intro h0
              have : ∀ y : BitVec 1, y = 0#1 ∨ y = 1#1 := by decide
              rcases this x with rfl | rfl <;> simp_all [bitOf]
            by_cases hz : bv_uint bg = 0
            · -- the response word passes
              refine ⟨bb, ⟨hlb.1.trans hw, ?_⟩, ?_⟩
              · rw [eval_muxE, hc]; simp only [hz, ne_eq, not_true_eq_false, decide_false, Bool.false_eq_true, if_false]
                rw [hlb.2]; exact_mod_cast (eval_castE σ hw lb.2).symm
              · simp only [wireF, List.map_cons, List.map_nil, List.getD_cons_zero, hog, hz, ne_eq,
                  not_true_eq_false, if_false]
                exact hrb
            · refine ⟨ba, ⟨hla.1, ?_⟩, ?_⟩
              · rw [eval_muxE, hc]; simp only [hz, ne_eq, not_false_eq_true, decide_true, if_true]
                exact hla.2
              · simp only [wireF, List.map_cons, List.map_nil, List.getD_cons_zero, hog, ne_eq, hz,
                  not_false_eq_true, if_true, hoa]
                rw [Int.emod_eq_of_lt (bv_uint_nonneg' ba) (bv_uint_lt' ba)]
          · simp at hl
      obtain ⟨b, hlb, hbv⟩ := hhead
      refine ⟨b :: cB, .cons hlb hcB, ?_⟩
      intro i b' hb'
      cases i with
      | zero =>
        simp only [List.getElem?_cons_zero, Option.some.injEq] at hb'; subst hb'
        simpa [wireF] using hbv
      | succ i =>
        simp only [List.getElem?_cons_succ] at hb'
        have := hW i b' hb'
        simpa [wireF] using this

theorem posOf_get : ∀ (l : List Nat) (k i : Nat), posOf l k = some i → l[i]? = some k :=
  posOf_spec

/-- **The spec's input from leaves of words reduced at the inputs' widths** is the input from the
words themselves. -/
theorem specIn_words {σ : Asg} {inW : List Nat} {ch : ChanS} {rls : List Leaf} {bs : List BV}
    {xs : List Int} (hR : LeavesRel σ rls bs) (hW : WordsRel bs xs) {s : SVal}
    (h : specInS inW ch rls = some s) :
    specIn inW ch (bs.map bv_uint) = specIn inW ch xs := by
  simp only [specInS, Option.map_eq_some_iff] at h
  obtain ⟨ls, hls, -⟩ := h
  unfold specIn
  congr 1
  apply List.map_congr_left
  intro k hk
  have hkr : k < inW.length := List.mem_range.mp hk
  -- the leaf of input k exists
  have hin : ∃ l, inLeaf inW ch rls k = some l := by
    have : ∀ (ks : List Nat) (ls : List Leaf), inLeaves inW ch rls ks = some ls → ∀ k ∈ ks, ∃ l, inLeaf inW ch rls k = some l := by
      intro ks
      induction ks with
      | nil => intro _ _ k hk; simp at hk
      | cons k0 ks ih =>
        intro ls h k hk
        simp only [inLeaves, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
          Option.some.injEq] at h
        obtain ⟨l, hl, r, hr, -⟩ := h
        rcases List.mem_cons.mp hk with rfl | hk
        · exact ⟨l, hl⟩
        · exact ih r hr k hk
    exact this _ ls hls k hk
  obtain ⟨l, hl⟩ := hin
  unfold inLeaf at hl
  unfold inVal
  cases hp : posOf ch.respIn k with
  | none => rfl
  | some i =>
    rw [hp] at hl
    simp only at hl
    cases hli : rls[i]? with
    | none => rw [hli] at hl; cases hl
    | some l' =>
      rw [hli] at hl
      simp only at hl
      split at hl
      · rename_i hwl
        obtain ⟨b, hb, hlb⟩ := LeavesRel.get hR hli
        have hbv := hW i b hb
        simp only [List.getD_eq_getElem?_getD, List.getElem?_map, hb, Option.map_some, Option.getD_some]
        rw [hbv]
        have hwd : b.width = inW.getD k 0 := by rw [hlb.1, hwl]
        rw [hwd]
        simp only [mk_bv, Int.emod_emod]
        congr 1
        simp [List.getD_eq_getElem?_getD]
      · cases hl

/-- Free response words denote the response, reduced at their widths. -/
theorem respBVs_words (ws : List Nat) (r : List Int) : WordsRel (respBVs ws r) r := by
  intro i b hb
  simp only [respBVs, List.getElem?_map, Option.map_eq_some_iff] at hb
  obtain ⟨j, hj, rfl⟩ := hb
  have hji : j = i := by
    have := (List.getElem?_eq_some_iff.mp hj)
    simpa using this.2.symm
  subst hji
  simp [mk_bv, bv_uint, Int.emod_emod]

/-- With observed words only, the leaves are the presented words themselves (exact values). -/
theorem wireFS_obs {σ : Asg} {oL rL : List Leaf} {oB : List BV} {o r : List Int}
    (ho : LeavesRel σ oL oB) (hoV : oB.map bv_uint = o) :
    ∀ (srcs : List WSrc) (cL : List Leaf), (srcs.all fun s => match s with | .obs _ => true | _ => false) = true →
      wireFS oL rL srcs = some cL → ∃ cB, LeavesRel σ cL cB ∧ cB.map bv_uint = wireF srcs o r
  | [], cL, _, h => by
      simp only [wireFS, Option.some.injEq] at h; subst h; exact ⟨[], .nil, rfl⟩
  | s :: ss, cL, hall, h => by
      simp only [List.all_cons, Bool.and_eq_true] at hall
      simp only [wireFS, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨l, hl, rest, hrest, rfl⟩ := h
      obtain ⟨cB, hcB, hV⟩ := wireFS_obs ho hoV ss rest hall.2 hrest
      cases s with
      | obs k =>
        simp only [wordS] at hl
        obtain ⟨b, hb, hlb⟩ := LeavesRel.get ho hl
        refine ⟨b :: cB, .cons hlb hcB, ?_⟩
        have hk : o.getD k 0 = bv_uint b := by
          rw [← hoV]; simp [List.getD_eq_getElem?_getD, List.getElem?_map, hb]
        simp only [List.map_cons, wireF, hk] at hV ⊢
        rw [hV]
      | resp _ => simp at hall
      | gated _ _ _ => simp at hall

/-! ## Outputs and states as leaves -/

/-- Some outputs of an output vector value, as leaves. -/
def outsL (so : SVal) (os : List Nat) : Option (List Leaf) := os.mapM (outLeaf so)

theorem outsL_sound {σ : Asg} {so : SVal} {outs : Array BV} (ho : SRel σ so (encBVs outs)) :
    ∀ (os : List Nat) (ls : List Leaf), outsL so os = some ls →
      LeavesRel σ ls (os.map fun o => outs.getD o default)
  | [], ls, h => by simp only [outsL, List.mapM_nil, Option.pure_def, Option.some.injEq] at h; subst h; exact .nil
  | o :: os, ls, h => by
      simp only [outsL, List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨l, hl, rest, hrest, rfl⟩ := h
      obtain ⟨b, hb, hlb⟩ := outLeaf_sound ho hl
      have hd : outs.getD o default = b := by simp [Array.getD_eq_getD_getElem?, hb]
      refine .cons (by show LeafRel σ l (outs.getD o default); rw [hd]; exact hlb) (outsL_sound ho os rest hrest)

theorem outVals_map (outs : Array BV) (os : List Nat) :
    (os.map fun o => outs.getD o default).map bv_uint = outVals outs os := by
  simp [outVals]

/-- Some flops of a state value, as leaves. -/
theorem flopsL_sound {σ : Asg} {s : SVal} {st : StateM} (hr : SRel σ s (StateM.encStateM st)) :
    ∀ (ks : List Nat) (ls : List Leaf), ks.mapM (flopE s) = some ls →
      LeavesRel σ ls (ks.map fun k => st.flops.getD k default)
  | [], ls, h => by simp only [List.mapM_nil, Option.pure_def, Option.some.injEq] at h; subst h; exact .nil
  | k :: ks, ls, h => by
      simp only [List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨⟨w, e⟩, he, rest, hrest, rfl⟩ := h
      obtain ⟨b, hb, hw, hu⟩ := flopE_sound hr he
      have hd : st.flops.getD k default = b := by simp [Array.getD_eq_getD_getElem?, hb]
      refine .cons ?_ (flopsL_sound hr ks rest hrest)
      show LeafRel σ ⟨w, e⟩ (st.flops.getD k default)
      rw [hd]; exact ⟨hw, hu⟩

/-- A state value's flops, as leaves. -/
def stLeaves (s : SVal) (n : Nat) : Option (List Leaf) := (List.range n).mapM (flopE s)

theorem range_getD_flops (st : StateM) {n : Nat} (hn : st.flops.size = n) :
    (List.range n).map (fun k => st.flops.getD k default) = st.flops.toList := by
  subst hn
  apply List.ext_getElem (by simp)
  intro i h1 h2
  simp [Array.getD_eq_getD_getElem?]
  have : i < st.flops.size := by simpa using h2
  simp [this]

theorem stLeaves_sound {σ : Asg} {s : SVal} {st : StateM} (hr : SRel σ s (StateM.encStateM st)) {n : Nat}
    (hn : st.flops.size = n) {ls : List Leaf} (h : stLeaves s n = some ls) :
    LeavesRel σ ls st.flops.toList := by
  have := flopsL_sound hr (List.range n) ls h
  rwa [range_getD_flops st hn] at this

theorem LeavesRel.append {σ : Asg} : ∀ {a c : List Leaf} {b d : List BV}, LeavesRel σ a b →
    LeavesRel σ c d → LeavesRel σ (a ++ c) (b ++ d)
  | _, _, _, _, .nil, h => h
  | _, _, _, _, .cons h1 h2, h => .cons h1 (LeavesRel.append h2 h)

/-- The glue's input leaves: the components' state values' flops, component by component. -/
def glueLeaves (cs : List CompS) (ss : List SVal) : Option (List Leaf) :=
  ((List.range cs.length).mapM fun i => do
     let s ← ss[i]?
     stLeaves s (cs.getD i default).LS.fws.length).map List.flatten

theorem glueLeaves_gen {σ : Asg} {cs : List CompS} {ss : List SVal} {st : Nat → StateM}
    (hR : ∀ i, i < cs.length → ∃ s, ss[i]? = some s ∧ SRel σ s (StateM.encStateM (st i)))
    (hn : ∀ i, i < cs.length → (st i).flops.size = (cs.getD i default).LS.fws.length) :
    ∀ (ks : List Nat) (lss : List (List Leaf)), (∀ i ∈ ks, i < cs.length) →
      ks.mapM (fun i => do
        let s ← ss[i]?
        stLeaves s (cs.getD i default).LS.fws.length) = some lss →
      LeavesRel σ lss.flatten (ks.flatMap fun i => (st i).flops.toList)
  | [], lss, _, h => by simp only [List.mapM_nil, Option.pure_def, Option.some.injEq] at h; subst h; exact .nil
  | i :: ks, lss, hks, h => by
      simp only [List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨ls, hls, rest, hrest, rfl⟩ := h
      have hi : i < cs.length := hks i (List.mem_cons_self ..)
      obtain ⟨s, hs, hsr⟩ := hR i hi
      obtain ⟨s', hs', hls'⟩ := hls
      rw [hs] at hs'
      cases hs'
      have h1 := stLeaves_sound hsr (hn i hi) hls'
      have h2 := glueLeaves_gen hR hn ks rest (fun j hj => hks j (List.mem_cons_of_mem _ hj)) hrest
      simp only [List.flatten_cons, List.flatMap_cons]
      exact LeavesRel.append h1 h2

theorem glueLeaves_sound {σ : Asg} {cs : List CompS} {ss : List SVal} {st : Nat → StateM}
    (hR : ∀ i, i < cs.length → ∃ s, ss[i]? = some s ∧ SRel σ s (StateM.encStateM (st i)))
    (hn : ∀ i, i < cs.length → (st i).flops.size = (cs.getD i default).LS.fws.length)
    {ls : List Leaf} (h : glueLeaves cs ss = some ls) :
    LeavesRel σ ls (glueIn cs.length st).toList := by
  simp only [glueLeaves, Option.map_eq_some_iff] at h
  obtain ⟨lss, hlss, rfl⟩ := h
  simp only [glueIn, List.toList_toArray]
  exact glueLeaves_gen hR hn _ lss (fun i hi => List.mem_range.mp hi) hlss

/-! ## The glue -/

/-- The glue is a combinational design: no flops, no memories, inputs below `nIn`. -/
def glueSideOK (DG : DesignCert) (nIn : Nat) : Bool :=
  DG.flops.size == 0 && DG.memories.size == 0 && inputOKB DG nIn && flopBoundOKB DG 0
    && edgesOKB DG (edgesAll DG)

theorem glue_runtime {DG : DesignCert} {nIn : Nat} (h : glueSideOK DG nIn = true) {i : RuntimeInput}
    (hi : i.size = nIn) : runtimeFullOKB DG i glueState (edgesAll DG) = true := by
  unfold glueSideOK at h
  simp only [Bool.and_eq_true, beq_iff_eq] at h
  obtain ⟨⟨⟨⟨hf, hm⟩, hin⟩, hfb⟩, hed⟩ := h
  unfold runtimeFullOKB runtimeOKB stateOKB
  simp only [Bool.and_eq_true]
  refine ⟨⟨⟨⟨⟨by simp [glueState, hf], by simp [hm]⟩, by rw [hi]; exact hin⟩, by simpa [glueState] using hfb⟩, hed⟩, ?_⟩
  apply flopShapeOKB_complete
  intro idx f hf'
  have : idx < DG.flops.size := (Array.getElem?_eq_some_iff.mp hf').1
  omega

/-- The glue's outputs on input leaves `ls`. -/
def glueRunS (DG : DesignCert) (RG : Stepper) (fuel : Nat) (st : SymSt) (ls : List Leaf) :
    Except String (SVal × SymSt) :=
  match symStep RG fuel st (.conc (encEdges (edgesAll DG))) (sListOf (ls.map fun p => SVal.bv p.1 p.2))
      (.conc (StateM.encStateM glueState)) with
  | .error m => .error m
  | .ok (sres, st1) =>
    match splitResult sres with
    | none => .error "the glue's answer is not a result record"
    | some (_, so) => .ok (so, st1)

theorem glueRunS_extends {DG : DesignCert} {RG : Stepper} {fuel : Nat} {st st' : SymSt} {ls : List Leaf}
    {so : SVal} (h : glueRunS DG RG fuel st ls = .ok (so, st')) : st.Extends st' := by
  unfold glueRunS at h
  split at h
  · cases h
  · rename_i sres st1 h1
    split at h
    · cases h
    · simp only [Except.ok.injEq, Prod.mk.injEq] at h
      obtain ⟨-, rfl⟩ := h
      exact symStep_extends h1

theorem glueRunS_sound {DG : DesignCert} {RG : Stepper} (hrG : MemResidual DG RG) (hAG : admitsWB DG = true)
    {nIn : Nat} (hside : glueSideOK DG nIn = true) {σ : Asg} {stF : SymSt} (hc : stF.Consistent σ)
    {fuel : Nat} {st st' : SymSt} {ls : List Leaf} {so : SVal}
    (h : glueRunS DG RG fuel st ls = .ok (so, st')) (hx : st'.Extends stF) {i : RuntimeInput}
    (hl : LeavesRel σ ls i.toList) (hi : i.size = nIn) :
    SRel σ so (encBVs (resM DG (edgesAll DG) i glueState).outputs) := by
  unfold glueRunS at h
  split at h
  · cases h
  · rename_i sres st1 h1
    split at h
    · cases h
    · rename_i sn so' hsplit
      simp only [Except.ok.injEq, Prod.mk.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      have rI : SRel σ (sListOf (ls.map fun p => SVal.bv p.1 p.2)) (encBVs i) := by
        have h2 := sListOf_rel ofBV (leaves_relLF hl)
        have : i = i.toList.toArray := by simp
        rw [this]
        unfold encBVs encArr
        rw [List.toList_toArray]
        exact h2
      have rres := symStep_eval (hrG hAG (glue_runtime hside hi)) h1 hc hx .conc rI .conc
      exact (splitResult_sound rres hsplit).2

/-! ## E's events, symbolically -/

/-- What the chain records of one E event: its allow literal, its presented words' literals. -/
structure ERec where
  al  : BVLogicalExpr
  obs : List BVLogicalExpr

def obsOK (d : DecE) : Bool := d.obs.all fun s => match s with | .obs _ => true | _ => false

/-- E's events of one product event, from E's state value `σE`. -/
def eChainS (DE : DesignCert) (RE : Stepper) (E : RefMapSpec) (oL rL : List Leaf) :
    SymSt → SVal → List DecE → Except String (List ERec × SVal × SymSt)
  | st, σE, [] => .ok ([], σE, st)
  | st, σE, d :: ds =>
    match E.chans[d.chan]?, wireFS oL rL d.resp, wireFS oL rL d.obs with
    | some ch, some eL, some xL =>
      match specInS E.specInW ch eL with
      | none => .error "an end-spec response word's width is not its input's"
      | some sIn =>
        match specEvalS DE RE E st σE (specIn0S E.specInW ch) with
        | .error m => .error m
        | .ok (_, so0, st1) =>
          match propOf so0 ch.allow, outsL so0 ch.obsOut with
          | some al, some gL =>
            if gL.length = xL.length then
              match specEvalS DE RE E st1 σE sIn with
              | .error m => .error m
              | .ok (σn, _, st2) =>
                match eChainS DE RE E oL rL st2 σn ds with
                | .error m => .error m
                | .ok (rest, σe, st3) =>
                    .ok (⟨al, (gL.zip xL).map fun gx => eqBvE gx.1 gx.2⟩ :: rest, σe, st3)
            else .error "an end-spec event presents a different number of words"
          | _, _ => .error "an end-spec channel's allow or presented words do not resolve"
    | _, _, _ => .error "an end-spec event's channel or words do not resolve"

theorem eChainS_extends {DE : DesignCert} {RE : Stepper} {E : RefMapSpec} {oL rL : List Leaf} :
    ∀ (ds : List DecE) (st : SymSt) (σE : SVal) (recs : List ERec) (σe : SVal) (st' : SymSt),
      eChainS DE RE E oL rL st σE ds = .ok (recs, σe, st') → st.Extends st'
  | [], st, σE, recs, σe, st', h => by
      simp only [eChainS, Except.ok.injEq, Prod.mk.injEq] at h; obtain ⟨-, -, rfl⟩ := h; exact .refl _
  | d :: ds, st, σE, recs, σe, st', h => by
      unfold eChainS at h
      split at h
      · split at h
        · cases h
        · split at h
          · cases h
          · rename_i x1 so0 st1 h1
            split at h
            · split at h
              · split at h
                · cases h
                · rename_i σn x2 st2 h2
                  split at h
                  · cases h
                  · rename_i rest σe' st3 h3
                    simp only [Except.ok.injEq, Prod.mk.injEq] at h
                    obtain ⟨-, -, rfl⟩ := h
                    exact (specEvalS_extends h1).trans ((specEvalS_extends h2).trans
                      (eChainS_extends ds _ _ _ _ _ h3))
              · cases h
            · cases h
      · cases h

/-- Pairwise equal leaves denote pairwise equal words. -/
theorem eqLits_sound {σ : Asg} : ∀ {gL xL : List Leaf} {gB xB : List BV}, LeavesRel σ gL gB →
    LeavesRel σ xL xB → gL.length = xL.length →
    (conjE ((gL.zip xL).map fun gx => eqBvE gx.1 gx.2)).eval σ = true → gB.map bv_uint = xB.map bv_uint
  | _, _, _, _, .nil, .nil, _, _ => rfl
  | _, _, _, _, .nil, .cons _ _, hl, _ => by simp at hl
  | _, _, _, _, .cons _ _, .nil, hl, _ => by simp at hl
  | _, _, _, _, .cons hp hps, .cons hq hqs, hl, hobs => by
      simp only [List.zip_cons_cons, List.map_cons, conjE, eval_and, Bool.and_eq_true] at hobs
      rw [eval_eqBvE hp.2 hq.2] at hobs
      simp only [List.map_cons, decide_eq_true_eq] at hobs ⊢
      rw [hobs.1, eqLits_sound hps hqs (by simpa using hl) hobs.2]

/-- The records denote E's events from state `s`: each allow literal is E's allow bit, and each
presented-words literal list, when true, says E presents the declared words. -/
def ERecsOK (σ : Asg) (DE : DesignCert) (E : RefMapSpec) (o r : List Int) :
    List ERec → StateM → List DecE → Prop
  | [], _, [] => True
  | rc :: rs, s, d :: ds => ∃ ch, E.chans[d.chan]? = some ch ∧
      rc.al.eval σ = propBit (specOuts DE E s ch []) ch.allow ∧
      ((conjE rc.obs).eval σ = true → outVals (specOuts DE E s ch []) ch.obsOut = wireF d.obs o r) ∧
      ERecsOK σ DE E o r rs (specStep DE E s ch (wireF d.resp o r)) ds
  | _, _, _ => False

/-- E's run over a product event's E events. -/
def eEvs (ds : List DecE) (o r : List Int) : List (Theory.Ev Nat (List Int)) :=
  ds.map fun d => (d.chan, wireF d.resp o r)

theorem eChainS_sound {DE : DesignCert} {RE : Stepper} {E : RefMapSpec}
    (hrE : MemResidual DE RE) (hAE : admitsWB DE = true) (hside : specSideOK DE E = true)
    {σ : Asg} {stF : SymSt} (hc : stF.Consistent σ) {oL rL : List Leaf} {oB rB : List BV}
    {o r : List Int} (ho : LeavesRel σ oL oB) (hoV : oB.map bv_uint = o) (hr : LeavesRel σ rL rB)
    (hrW : WordsRel rB r) :
    ∀ (ds : List DecE) (st : SymSt) (σE : SVal) (sE : StateM) (recs : List ERec) (σe : SVal) (st' : SymSt),
      (ds.all obsOK) = true →
      eChainS DE RE E oL rL st σE ds = .ok (recs, σe, st') → st'.Extends stF →
      SpecSt E sE → SRel σ σE (StateM.encStateM sE) →
      ERecsOK σ DE E o r recs sE ds ∧ SRel σ σe (StateM.encStateM ((specOf DE E).run sE (eEvs ds o r)))
  | [], st, σE, sE, recs, σe, st', _, h, _, _, hS => by
      simp only [eChainS, Except.ok.injEq, Prod.mk.injEq] at h
      obtain ⟨rfl, rfl, -⟩ := h
      exact ⟨trivial, hS⟩
  | d :: ds, st, σE, sE, recs, σe, st', hok, h, hx, hsE, hS => by
      simp only [List.all_cons, Bool.and_eq_true] at hok
      unfold eChainS at h
      split at h
      · rename_i ch eL xL hch heL hxL
        split at h
        · cases h
        · rename_i sIn hIn
          split at h
          · cases h
          · rename_i x1 so0 st1 h1
            split at h
            · rename_i al gL hal hgL
              split at h
              · rename_i hlen
                split at h
                · cases h
                · rename_i σn x2 st2 h2
                  split at h
                  · cases h
                  · rename_i rest σe' st3 h3
                    simp only [Except.ok.injEq, Prod.mk.injEq] at h
                    obtain ⟨rfl, rfl, rfl⟩ := h
                    have x3 := eChainS_extends ds _ _ _ _ _ h3
                    have x2 := (specEvalS_extends h2).trans x3
                    have f1 := specEvalS_sound hrE hAE hside hc h1 (x2.trans hx) hsE hS
                      (specIn0S_rel σ E.specInW ch)
                    obtain ⟨eB, heB, heW⟩ := wireFS_sound ho hoV hr hrW d.resp eL heL
                    have rIn := specInS_rel heB hIn
                    rw [specIn_words heB heW hIn] at rIn
                    have f2 := specEvalS_sound hrE hAE hside hc h2 (x3.trans hx) hsE hS rIn
                    have hsn := specStep_specSt hAE hside hsE ch (wireF d.resp o r)
                    obtain ⟨ih1, ih2⟩ := eChainS_sound hrE hAE hside hc ho hoV hr hrW ds st2 σn _ rest σe' st3
                      hok.2 h3 hx hsn f2.1
                    refine ⟨⟨ch, hch, propOf_sound f1.2 hal, fun hobs => ?_, ih1⟩, ?_⟩
                    · obtain ⟨xB, hxB, hxV⟩ := wireFS_obs ho hoV d.obs xL hok.1 hxL
                      have hgB := outsL_sound f1.2 ch.obsOut gL hgL
                      rw [← outVals_map, ← hxV]
                      exact eqLits_sound hgB hxB hlen hobs
                    · simp only [eEvs, List.map_cons, Theory.Spec.run]
                      have : (specOf DE E).δ sE d.chan (wireF d.resp o r) = specStep DE E sE ch (wireF d.resp o r) := by
                        simp [specOf, hch]
                      rw [this]
                      exact ih2
              · cases h
            · cases h
      · cases h

theorem eRecs_facts {σ : Asg} {DE : DesignCert} {E : RefMapSpec} {o r : List Int} :
    ∀ (recs : List ERec) (s : StateM) (ds : List DecE), ERecsOK σ DE E o r recs s ds →
      (∀ rc ∈ recs, rc.al.eval σ = true ∧ (conjE rc.obs).eval σ = true) →
      (specOf DE E).Valid s (eEvs ds o r)
      ∧ (specOf DE E).annot s (eEvs ds o r) = ds.map fun d => (d.chan, (wireF d.obs o r, wireF d.resp o r))
  | [], _, [], _, _ => ⟨trivial, rfl⟩
  | rc :: rs, s, d :: ds, ⟨ch, hch, hal, hob, hrest⟩, hall => by
      have h0 := hall rc (List.mem_cons_self ..)
      obtain ⟨ihv, iha⟩ := eRecs_facts rs _ ds hrest (fun x hx => hall x (List.mem_cons_of_mem _ hx))
      have hδ : (specOf DE E).δ s d.chan (wireF d.resp o r) = specStep DE E s ch (wireF d.resp o r) := by
        simp [specOf, hch]
      refine ⟨⟨?_, ?_⟩, ?_⟩
      · simp only [specOf, hch]; rw [← hal]; exact h0.1
      · rw [hδ]; exact ihv
      · simp only [eEvs, List.map_cons, Theory.Spec.annot]
        rw [hδ]
        have hout : (specOf DE E).out s d.chan = wireF d.obs o r := by
          simp only [specOf, hch]; exact hob h0.2
        rw [hout]
        exact congrArg _ iha
  | [], _, _ :: _, h, _ => by simp [ERecsOK] at h
  | _ :: _, _, [], h, _ => by simp [ERecsOK] at h

/-! ## Response bounds -/

/-- Response word `l` is below `b`. -/
def rokLit (l : Leaf) (b : Nat) : BVLogicalExpr := advLit (SInt.lt (SInt.ofUint l.2) (SInt.lit b))

theorem eval_rokLit {σ : Asg} {l : Leaf} {bx : BV} (hx : LeafRel σ l bx) (b : Nat) :
    (rokLit l b).eval σ = decide (bv_uint bx < b) := by
  simp only [rokLit, eval_advLit, SInt.bit_lt, SInt.val_ofUint, SInt.val_lit, ← hx.2]

/-- The bound literals of a product channel, each bound at most the word's range. -/
def rokLits (rL : List Leaf) : List (Nat × Nat) → Option (List BVLogicalExpr)
  | [] => some []
  | (j, b) :: bs => do
      let l ← rL[j]?
      let rest ← rokLits rL bs
      if b ≤ 2 ^ l.1 then pure (rokLit l b :: rest) else none

theorem rokLits_true {σ : Asg} {rL : List Leaf} {rB : List BV} {r : List Int} (hr : LeavesRel σ rL rB)
    (hrW : WordsRel rB r) :
    ∀ (bs : List (Nat × Nat)) (ls : List BVLogicalExpr), rokLits rL bs = some ls → RokOK bs r →
      (conjE ls).eval σ = true
  | [], ls, h, _ => by simp only [rokLits, Option.some.injEq] at h; subst h; rfl
  | (j, b) :: bs, ls, h, hok => by
      simp only [rokLits, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨l, hl, rest, hrest, h⟩ := h
      split at h
      · rename_i hb
        simp only [Option.pure_def, Option.some.injEq] at h
        subst h
        obtain ⟨bx, hbx, hlx⟩ := LeavesRel.get hr hl
        have hv := hrW j bx hbx
        have hj := hok (j, b) (List.mem_cons_self ..)
        simp only at hj
        have hwd : bx.width = l.1 := hlx.1
        have hlt : r.getD j 0 < 2 ^ bx.width := by
          rw [hwd]; exact Int.lt_of_lt_of_le hj.2 (by exact_mod_cast hb)
        rw [Int.emod_eq_of_lt hj.1 hlt] at hv
        simp only [conjE, eval_and, eval_rokLit hlx, hv, hj.2, decide_true, Bool.true_and]
        exact rokLits_true hr hrW bs rest hrest (fun x hx => hok x (List.mem_cons_of_mem _ hx))
      · cases h

/-! ## The product's channels, unfolded -/

section
variable {DSs : List DesignCert} {ps : ProdSpec} {σ : Nat → StateM} {k : Nat} {r : List Int}

theorem prodSpec_solo {i c : Nat} (hk : ps.ents[k]? = some (.solo i c)) :
    (prodSpec DSs ps).en σ k = (compSpec DSs ps i).en (σ i) c
    ∧ (prodSpec DSs ps).out σ k = (compSpec DSs ps i).out (σ i) c
    ∧ (prodSpec DSs ps).δ σ k r = Theory.upd σ i ((compSpec DSs ps i).δ (σ i) c r) := by
  simp [prodSpec, Theory.Spec.prodN, pdOf, hk, PEnt.pd]

theorem prodSpec_wire {i c j d : Nat} {srcs : List WSrc} (hk : ps.ents[k]? = some (.wire i c j d srcs)) :
    (prodSpec DSs ps).en σ k = ((compSpec DSs ps i).en (σ i) c && (compSpec DSs ps j).en (σ j) d)
    ∧ (prodSpec DSs ps).out σ k = (compSpec DSs ps i).out (σ i) c
    ∧ (prodSpec DSs ps).δ σ k r = Theory.upd (Theory.upd σ i ((compSpec DSs ps i).δ (σ i) c r)) j
        ((compSpec DSs ps j).δ (σ j) d (wireF srcs ((compSpec DSs ps i).out (σ i) c) r)) := by
  simp [prodSpec, Theory.Spec.prodN, pdOf, hk, PEnt.pd]

theorem prodSpec_none (hk : ps.ents[k]? = none) : (prodSpec DSs ps).en σ k = false := by
  simp [prodSpec, Theory.Spec.prodN, pdOf, hk]

end

/-! ## The state variables -/

/-- Component `i`'s first state variable. -/
def baseOf (cs : List CompS) (i : Nat) : Nat := ((cs.take i).map fun c => c.LS.fws.length).sum

/-- The number of state variables. -/
def nStateOf (cs : List CompS) : Nat := (cs.map fun c => c.LS.fws.length).sum

/-- Component `i`'s state value: its flops as variables from its base on. -/
def σVof (cs : List CompS) (i : Nat) : SVal := stateVar (cs.getD i default).LS (baseOf cs i)

/-- The values the state variables take: the components' flops, from component `i` on. -/
def xsFrom (σ : Nat → StateM) : Nat → List CompS → List PBV
  | _, [] => []
  | i, _ :: cs => stateVals (σ i) ++ xsFrom σ (i + 1) cs

theorem xsFrom_agree {σa : Asg} {σ : Nat → StateM} :
    ∀ (cs : List CompS) (i0 b0 : Nat), (∀ j, j < cs.length → StMatches (cs.getD j default).LS (σ (i0 + j))) →
      (∀ j, j < cs.length → (cs.getD j default).LS.mds = []) →
      AgreeAt σa b0 (xsFrom σ i0 cs) →
      (xsFrom σ i0 cs).length = nStateOf cs
      ∧ ∀ j, j < cs.length → AgreeAt σa (b0 + baseOf cs j) (stateVals (σ (i0 + j)))
  | [], _, _, _, _, _ => ⟨rfl, fun j hj => by simp at hj⟩
  | c :: cs, i0, b0, hm, hmd, ha => by
      have hm0 : StMatches c.LS (σ i0) := by simpa using hm 0 (by simp)
      have hmd0 : c.LS.mds = [] := by simpa using hmd 0 (by simp)
      have hlen0 : (stateVals (σ i0)).length = c.LS.fws.length := by
        rw [stateVals_length hm0]; simp [layoutSize, hmd0]
      simp only [xsFrom] at ha
      rw [AgreeAt_append] at ha
      obtain ⟨ih1, ih2⟩ := xsFrom_agree cs (i0 + 1) (b0 + (stateVals (σ i0)).length)
        (fun j hj => by simpa [Nat.add_assoc, Nat.add_comm 1 j] using hm (j + 1) (by simpa using hj))
        (fun j hj => by simpa using hmd (j + 1) (by simpa using hj)) ha.2
      refine ⟨by simp [xsFrom, nStateOf, hlen0, ih1, nStateOf], fun j hj => ?_⟩
      cases j with
      | zero => simpa [baseOf] using ha.1
      | succ j =>
        have := ih2 j (by simpa using hj)
        rw [hlen0] at this
        simpa [baseOf, Nat.add_assoc, Nat.add_comm 1 j, Nat.add_left_comm] using this

theorem xsFrom_length {σ : Nat → StateM} :
    ∀ (cs : List CompS) (i0 : Nat), (∀ j, j < cs.length → StMatches (cs.getD j default).LS (σ (i0 + j))) →
      (∀ j, j < cs.length → (cs.getD j default).LS.mds = []) → (xsFrom σ i0 cs).length = nStateOf cs
  | [], _, _, _ => rfl
  | c :: cs, i0, hm, hmd => by
      have hm0 : StMatches c.LS (σ i0) := by simpa using hm 0 (by simp)
      have hmd0 : c.LS.mds = [] := by simpa using hmd 0 (by simp)
      have hlen0 : (stateVals (σ i0)).length = c.LS.fws.length := by
        rw [stateVals_length hm0]; simp [layoutSize, hmd0]
      have ih := xsFrom_length cs (i0 + 1)
        (fun j hj => by simpa [Nat.add_assoc, Nat.add_comm 1 j] using hm (j + 1) (by simpa using hj))
        (fun j hj => by simpa using hmd (j + 1) (by simpa using hj))
      simp [xsFrom, nStateOf, hlen0, ih, nStateOf]

/-! ## One product channel's run -/

/-- One component's event, symbolically: its allow literal, its presented words, its next state. -/
def compStepS (DS : DesignCert) (RS : Stepper) (c : CompS) (ch : ChanS) (σV : SVal) (rL : List Leaf)
    (st : SymSt) : Except String (BVLogicalExpr × List Leaf × SVal × SymSt) :=
  match specEvalS DS RS c.rm st σV (specIn0S c.specInW ch) with
  | .error m => .error m
  | .ok (_, so0, st1) =>
    match propOf so0 ch.allow, outsL so0 ch.obsOut, specInS c.specInW ch rL with
    | some en, some oL, some sIn =>
      match specEvalS DS RS c.rm st1 σV sIn with
      | .error m => .error m
      | .ok (σn, _, st2) => .ok (en, oL, σn, st2)
    | _, _, _ => .error "a channel's allow bit, presented words or response words do not resolve"

theorem compStepS_extends {DS : DesignCert} {RS : Stepper} {c : CompS} {ch : ChanS} {σV : SVal}
    {rL : List Leaf} {st st' : SymSt} {en : BVLogicalExpr} {oL : List Leaf} {σn : SVal}
    (h : compStepS DS RS c ch σV rL st = .ok (en, oL, σn, st')) : st.Extends st' := by
  unfold compStepS at h
  split at h
  · cases h
  · rename_i x so0 st1 h1
    split at h
    · split at h
      · cases h
      · rename_i σn' x2 st2 h2
        simp only [Except.ok.injEq, Prod.mk.injEq] at h
        obtain ⟨-, -, -, rfl⟩ := h
        exact (specEvalS_extends h1).trans (specEvalS_extends h2)
    · cases h

theorem compStepS_sound {DS : DesignCert} {RS : Stepper} {c : CompS} (hrS : MemResidual DS RS)
    (hAS : admitsWB DS = true) (hside : specSideOK DS c.rm = true) {σa : Asg} {stF : SymSt}
    (hc : stF.Consistent σa) {ch : ChanS} {σV : SVal} {rL : List Leaf} {st st' : SymSt}
    {en : BVLogicalExpr} {oL : List Leaf} {σn : SVal}
    (h : compStepS DS RS c ch σV rL st = .ok (en, oL, σn, st')) (hx : st'.Extends stF)
    {s : StateM} (hs : SpecSt c.rm s) (hS : SRel σa σV (StateM.encStateM s)) {rB : List BV} {xs : List Int}
    (hr : LeavesRel σa rL rB) (hrW : WordsRel rB xs) :
    en.eval σa = propBit (specOuts DS c.rm s ch []) ch.allow
    ∧ LeavesRel σa oL (ch.obsOut.map fun o => (specOuts DS c.rm s ch []).getD o default)
    ∧ SRel σa σn (StateM.encStateM (specStep DS c.rm s ch xs)) := by
  unfold compStepS at h
  split at h
  · cases h
  · rename_i x so0 st1 h1
    split at h
    · rename_i en' oL' sIn hen hoL hIn
      split at h
      · cases h
      · rename_i σn' x2 st2 h2
        simp only [Except.ok.injEq, Prod.mk.injEq] at h
        obtain ⟨rfl, rfl, rfl, rfl⟩ := h
        have f1 := specEvalS_sound hrS hAS hside hc h1 ((specEvalS_extends h2).trans hx) hs hS
          (specIn0S_rel σa c.specInW ch)
        have rIn := specInS_rel hr hIn
        rw [specIn_words hr hrW hIn] at rIn
        have f2 := specEvalS_sound hrS hAS hside hc h2 hx hs hS rIn
        exact ⟨propOf_sound f1.2 hen, outsL_sound f1.2 ch.obsOut oL' hoL, f2.1⟩
    · cases h

/-- A stepper that never answers: the default of a list of steppers. -/
def stepNone : Stepper := ⟨fun _ _ _ _ _ => .error "no stepper", fun h => by cases h⟩

/-- The producer of a product channel. -/
def PEnt.prod : PEnt → Nat × Nat
  | .solo i c => (i, c)
  | .wire i c _ _ _ => (i, c)

/-- One product channel's symbolic run from the free product state. -/
structure RunPR where
  st   : SymSt
  enL  : BVLogicalExpr
  rokL : BVLogicalExpr
  invA : BVLogicalExpr
  invB : BVLogicalExpr
  piB  : SVal
  recs : List ERec
  σe   : SVal

/-- The consumer's event of a wire, symbolically: its allow literal and its next state. -/
def consS (DSs : List DesignCert) (RSs : List Stepper) (cs : List CompS) (oL rL : List Leaf) (st : SymSt) :
    PEnt → Except String (BVLogicalExpr × Option (Nat × SVal) × SymSt)
  | .solo _ _ => .ok (.const true, none, st)
  | .wire _ _ j d srcs =>
    match (cs.getD j default).chans[d]?, wireFS oL rL srcs with
    | some chC, some cL =>
      match compStepS (DSs.getD j default) (RSs.getD j stepNone) (cs.getD j default) chC (σVof cs j) cL st with
      | .error m => .error m
      | .ok (enC, _, σnC, st2) => .ok (enC, some (j, σnC), st2)
    | _, _ => .error "a wire's consumer channel or words do not resolve"

/-- The next product state's component values. -/
def nextVs (cs : List CompS) (i : Nat) (σnP : SVal) (cu : Option (Nat × SVal)) : List SVal :=
  (List.range cs.length).map fun l =>
    if l = i then σnP else match cu with
      | some (j, σnC) => if l = j then σnC else σVof cs l
      | none => σVof cs l

def runPR (DSs : List DesignCert) (RSs : List Stepper) (DE DG : DesignCert) (RE RG : Stepper)
    (ps : ProdSpec) (k : Nat) : Except String RunPR :=
  match ps.ents[k]? with
  | none => .error "no such product channel"
  | some ent =>
    match (ps.comps.getD ent.prod.1 default).chans[ent.prod.2]? with
    | none => .error "a product channel's producer channel is not declared"
    | some chP =>
      match compStepS (DSs.getD ent.prod.1 default) (RSs.getD ent.prod.1 stepNone) (ps.comps.getD ent.prod.1 default)
          chP (σVof ps.comps ent.prod.1)
          (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps))
          ⟨nStateOf ps.comps + (respWs (ps.comps.getD ent.prod.1 default).specInW chP).length, #[]⟩ with
      | .error m => .error m
      | .ok (enP, oL, σnP, st1) =>
        match consS DSs RSs ps.comps oL
            (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps)) st1 ent with
        | .error m => .error m
        | .ok (enC, cu, st2) =>
          match glueLeaves ps.comps ((List.range ps.comps.length).map (σVof ps.comps)),
              glueLeaves ps.comps (nextVs ps.comps ent.prod.1 σnP cu),
              rokLits (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps))
                (ps.rok.getD k []) with
          | some lsA, some lsB, some rks =>
            match glueRunS DG RG ps.fuelG st2 lsA with
            | .error m => .error m
            | .ok (soA, st3) =>
              match glueRunS DG RG ps.fuelG st3 lsB with
              | .error m => .error m
              | .ok (soB, st4) =>
                match outLeaves soA ps.alpha ps.E.LS.fws, outLeaves soB ps.alpha ps.E.LS.fws,
                    propOf soA ps.inv, propOf soB ps.inv with
                | some lA, some lB, some invA, some invB =>
                  match eChainS DE RE ps.E.rm oL
                      (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps))
                      st4 (leafState lA) (ps.dec.getD k []) with
                  | .error m => .error m
                  | .ok (recs, σe, st5) =>
                    .ok ⟨st5, .gate .and enP enC, conjE rks, invA, invB, leafState lB, recs, σe⟩
                | _, _, _, _ => .error "the glue's alpha or invariant outputs do not resolve"
          | _, _, _ => .error "the glue's inputs or a response bound do not resolve"

/-! ## Targets, obligations, the base, the check -/

inductive PTarget where
  | pres
  | allow (m : Nat)
  | obs (m : Nat)
  | comm (g : List Nat)
  deriving Repr, Inhabited, DecidableEq

def targetsPR (ps : ProdSpec) (k : Nat) : List PTarget :=
  [.pres] ++ (List.range (ps.dec.getD k []).length).flatMap (fun m => [.allow m, .obs m])
    ++ ps.groups.map .comm

def badPR (R : RunPR) : PTarget → Option BVLogicalExpr
  | .pres => some (.not R.invB)
  | .allow m => (R.recs[m]?).map fun rc => .not rc.al
  | .obs m => (R.recs[m]?).map fun rc => .not (conjE rc.obs)
  | .comm g => (groupLit R.piB R.σe g).map .not

def oblPR (R : RunPR) (t : PTarget) : Option BVLogicalExpr :=
  (badPR R t).map fun bad => coi R.st (conjE [R.invA, R.enL, R.rokL, bad])

/-- The constants of an `init` list, as (flop, value) pairs. -/
def initCs (init : List InitE) : List (Nat × Int) :=
  init.zipIdx.filterMap fun ek => match ek.1 with
    | .cnst v => some (ek.2, v)
    | _ => none

/-- The components' `init` constants, as literals on the free state. -/
def compInitLits (cs : List CompS) : Option (List BVLogicalExpr) :=
  ((List.range cs.length).mapM fun i => (initCs (cs.getD i default).init).mapM (valLit (σVof cs i))).map
    List.flatten

/-- BASE: the components meet their `init` constants, and the invariant or E's `init` constants fail. -/
def baseRunPR (DG : DesignCert) (RG : Stepper) (ps : ProdSpec) : Except String (SymSt × BVLogicalExpr) :=
  match glueLeaves ps.comps ((List.range ps.comps.length).map (σVof ps.comps)) with
  | none => .error "the glue's inputs do not resolve"
  | some lsA =>
    match glueRunS DG RG ps.fuelG ⟨nStateOf ps.comps, #[]⟩ lsA with
    | .error m => .error m
    | .ok (soA, st) =>
      match outLeaves soA ps.alpha ps.E.LS.fws, propOf soA ps.inv, compInitLits ps.comps with
      | some lA, some invA, some cls =>
        match (initCs ps.E.init).mapM (valLit (leafState lA)) with
        | some els => .ok (st, coi st (conjE [conjE cls, .not (conjE (invA :: els))]))
        | none => .error "an end-spec init constant does not resolve"
      | _, _, _ => .error "the glue's outputs or an init constant do not resolve"

/-- The side conditions: the components, E and the glue are of their declared shapes, memory-free,
the map has a word per E flop, every E flop is in a group, wires join different components below
`N`, and E's presented words are read from the product's presented words only. -/
def sidePR (DSs : List DesignCert) (DE DG : DesignCert) (ps : ProdSpec) : Bool :=
  (List.range ps.comps.length).all (fun i => specSideOK (DSs.getD i default) (ps.comps.getD i default).rm
      && (ps.comps.getD i default).LS.mds.isEmpty)
  && specSideOK DE ps.E.rm && ps.E.LS.mds.isEmpty
  && glueSideOK DG (nStateOf ps.comps)
  && ps.alpha.length == ps.E.LS.fws.length
  && (List.range ps.E.LS.fws.length).all (fun f => ps.groups.any (·.contains f))
  && ps.ents.all (fun e => match e with
      | .wire i _ j _ _ => i != j && decide (i < ps.comps.length) && decide (j < ps.comps.length)
      | .solo i _ => decide (i < ps.comps.length))
  && ps.dec.all (fun ds => ds.all obsOK)

/-- **The product check.** `pfB` is the base's proof, `pfS[k][t]` product channel `k`'s target `t`'s. -/
def runProdRefOf (DSs : List DesignCert) (RSs : List Stepper) (DE DG : DesignCert) (RE RG : Stepper)
    (ps : ProdSpec) (pfB : ByteArray) (pfS : List (List ByteArray)) : Bool :=
  sidePR DSs DE DG ps
  && (match baseRunPR DG RG ps with
      | .ok (st, φ) => scopedB st && checkUnsat φ pfB
      | .error _ => false)
  && (List.range ps.ents.length).all fun k =>
      match runPR DSs RSs DE DG RE RG ps k with
      | .ok R => scopedB R.st && (targetsPR ps k).zipIdx.all fun (t, ti) =>
          match oblPR R t with
          | some φ => checkUnsat φ ((pfS.getD k []).getD ti ByteArray.empty)
          | none => false
      | .error _ => false

/-! ## Taking the check apart -/

section
variable {DSs : List DesignCert} {RSs : List Stepper} {DE DG : DesignCert} {RE RG : Stepper}
  {ps : ProdSpec} {pfB : ByteArray} {pfS : List (List ByteArray)}

theorem pr_parts (h : runProdRefOf DSs RSs DE DG RE RG ps pfB pfS = true) :
    sidePR DSs DE DG ps = true
    ∧ (∃ st φ, baseRunPR DG RG ps = .ok (st, φ) ∧ scopedB st = true ∧ BVLogicalExpr.Unsat φ)
    ∧ ∀ k, k < ps.ents.length → ∃ R, runPR DSs RSs DE DG RE RG ps k = .ok R ∧ scopedB R.st = true
        ∧ ∀ t ∈ targetsPR ps k, ∃ φ, oblPR R t = some φ ∧ BVLogicalExpr.Unsat φ := by
  unfold runProdRefOf at h
  simp only [Bool.and_eq_true] at h
  obtain ⟨⟨hside, hb⟩, hs⟩ := h
  refine ⟨hside, ?_, ?_⟩
  · split at hb
    · rename_i st φ hrun
      simp only [Bool.and_eq_true] at hb
      exact ⟨st, φ, hrun, hb.1, checkUnsat_sound hb.2⟩
    · cases hb
  · intro k hk
    have h2 := (List.all_eq_true.mp hs) k (List.mem_range.mpr hk)
    split at h2
    · rename_i R hR
      simp only [Bool.and_eq_true] at h2
      refine ⟨R, hR, h2.1, fun t ht => ?_⟩
      obtain ⟨ti, hti, rfl⟩ := List.getElem_of_mem ht
      have h3 := (List.all_eq_true.mp h2.2) ((targetsPR ps k)[ti], ti)
        (List.mem_zipIdx_iff_getElem?.mpr (by simp))
      simp only at h3
      cases ho : oblPR R (targetsPR ps k)[ti] with
      | none => rw [ho] at h3; cases h3
      | some φ => rw [ho] at h3; exact ⟨φ, rfl, checkUnsat_sound h3⟩
    · cases h2

theorem side_parts (h : sidePR DSs DE DG ps = true) :
    (∀ i, i < ps.comps.length → specSideOK (DSs.getD i default) (ps.comps.getD i default).rm = true
        ∧ (ps.comps.getD i default).LS.mds = [])
    ∧ specSideOK DE ps.E.rm = true ∧ ps.E.LS.mds = []
    ∧ glueSideOK DG (nStateOf ps.comps) = true
    ∧ ps.alpha.length = ps.E.LS.fws.length
    ∧ (∀ f, f < ps.E.LS.fws.length → ∃ g ∈ ps.groups, f ∈ g)
    ∧ (∀ e ∈ ps.ents, match e with
        | .wire i _ j _ _ => i ≠ j ∧ i < ps.comps.length ∧ j < ps.comps.length
        | .solo i _ => i < ps.comps.length)
    ∧ (∀ ds ∈ ps.dec, ds.all obsOK = true) := by
  unfold sidePR at h
  simp only [Bool.and_eq_true, List.all_eq_true, List.isEmpty_iff, beq_iff_eq, List.mem_range] at h
  obtain ⟨⟨⟨⟨⟨⟨⟨hc, hE⟩, hEm⟩, hg⟩, ha⟩, hgr⟩, hent⟩, hdec⟩ := h
  refine ⟨fun i hi => hc i hi, hE, hEm, hg, ha, fun f hf => ?_, fun e he => ?_,
    fun ds hds => List.all_eq_true.mpr (hdec ds hds)⟩
  · obtain ⟨g, hg, hfg⟩ := List.any_eq_true.mp (hgr f hf)
    exact ⟨g, hg, by simpa using hfg⟩
  · have := hent e he
    cases e with
    | wire i c j d srcs => simp only [bne_iff_ne, ne_eq, Bool.and_eq_true, decide_eq_true_eq] at this; exact ⟨this.1.1, this.1.2, this.2⟩
    | solo i c => simpa using this

theorem consS_extends {cs : List CompS} {oL rL : List Leaf} {st st' : SymSt} {ent : PEnt}
    {en : BVLogicalExpr} {cu : Option (Nat × SVal)} (h : consS DSs RSs cs oL rL st ent = .ok (en, cu, st')) :
    st.Extends st' := by
  cases ent with
  | solo i c =>
    simp only [consS, Except.ok.injEq, Prod.mk.injEq] at h
    obtain ⟨-, -, rfl⟩ := h; exact .refl _
  | wire i c j d srcs =>
    simp only [consS] at h
    split at h
    · split at h
      · cases h
      · rename_i x1 x2 σn st2 h2
        simp only [Except.ok.injEq, Prod.mk.injEq] at h
        obtain ⟨-, -, rfl⟩ := h
        exact compStepS_extends h2
    · cases h

theorem runPR_parts {k : Nat} {R : RunPR} (h : runPR DSs RSs DE DG RE RG ps k = .ok R) :
    ∃ ent chP enP oL σnP st1 enC cu st2 lsA lsB rks soA st3 soB st4 lA lB invA invB,
      ps.ents[k]? = some ent
      ∧ (ps.comps.getD ent.prod.1 default).chans[ent.prod.2]? = some chP
      ∧ compStepS (DSs.getD ent.prod.1 default) (RSs.getD ent.prod.1 stepNone) (ps.comps.getD ent.prod.1 default)
          chP (σVof ps.comps ent.prod.1)
          (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps))
          ⟨nStateOf ps.comps + (respWs (ps.comps.getD ent.prod.1 default).specInW chP).length, #[]⟩
          = .ok (enP, oL, σnP, st1)
      ∧ consS DSs RSs ps.comps oL
          (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps)) st1 ent
          = .ok (enC, cu, st2)
      ∧ glueLeaves ps.comps ((List.range ps.comps.length).map (σVof ps.comps)) = some lsA
      ∧ glueLeaves ps.comps (nextVs ps.comps ent.prod.1 σnP cu) = some lsB
      ∧ rokLits (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps))
          (ps.rok.getD k []) = some rks
      ∧ glueRunS DG RG ps.fuelG st2 lsA = .ok (soA, st3)
      ∧ glueRunS DG RG ps.fuelG st3 lsB = .ok (soB, st4)
      ∧ outLeaves soA ps.alpha ps.E.LS.fws = some lA ∧ outLeaves soB ps.alpha ps.E.LS.fws = some lB
      ∧ propOf soA ps.inv = some invA ∧ propOf soB ps.inv = some invB
      ∧ eChainS DE RE ps.E.rm oL
          (respLeaves (respWs (ps.comps.getD ent.prod.1 default).specInW chP) (nStateOf ps.comps)) st4
          (leafState lA) (ps.dec.getD k []) = .ok (R.recs, R.σe, R.st)
      ∧ R.enL = .gate .and enP enC ∧ R.rokL = conjE rks ∧ R.invA = invA ∧ R.invB = invB
      ∧ R.piB = leafState lB := by
  unfold runPR at h
  split at h
  · cases h
  · rename_i ent hent
    split at h
    · cases h
    · rename_i chP hchP
      split at h
      · cases h
      · rename_i enP oL σnP st1 h1
        split at h
        · cases h
        · rename_i enC cu st2 h2
          split at h
          · rename_i lsA lsB rks hA hB hrk
            split at h
            · cases h
            · rename_i soA st3 h3
              split at h
              · cases h
              · rename_i soB st4 h4
                split at h
                · rename_i lA lB invA invB hlA hlB hiA hiB
                  split at h
                  · cases h
                  · rename_i recs σe st5 h5
                    simp only [Except.ok.injEq] at h
                    subst h
                    exact ⟨ent, chP, enP, oL, σnP, st1, enC, cu, st2, lsA, lsB, rks, soA, st3, soB, st4, lA, lB,
                      invA, invB, hent, hchP, h1, h2, hA, hB, hrk, h3, h4, hlA, hlB, hiA, hiB, h5, rfl, rfl, rfl,
                      rfl, rfl⟩
                · cases h
          · cases h

end

/-! ## Soundness -/

theorem specNorm_size {sp : RefMapSpec} {s : StateM} (h : SpecNorm sp s) : s.flops.size = sp.LS.fws.length := by
  have := congrArg List.length h.1.2
  simpa using this

theorem glueIn_size {cs : List CompS} {σ : Nat → StateM}
    (h : ∀ i, i < cs.length → (σ i).flops.size = (cs.getD i default).LS.fws.length) :
    (glueIn cs.length σ).size = nStateOf cs := by
  have gen : ∀ (cs' : List CompS) (i0 : Nat), (∀ j, j < cs'.length → (σ (i0 + j)).flops.size = (cs'.getD j default).LS.fws.length) →
      ((List.range' i0 cs'.length).flatMap fun i => (σ i).flops.toList).length = nStateOf cs' := by
    intro cs'
    induction cs' with
    | nil => intro _ _; simp [nStateOf]
    | cons c cs' ih =>
      intro i0 hj
      have h0 := hj 0 (by simp)
      have ih' := ih (i0 + 1) (fun j hj' => by simpa [Nat.add_assoc, Nat.add_comm 1 j] using hj (j + 1) (by simpa using hj'))
      simp only [List.length_cons, List.range'_succ, List.flatMap_cons, List.length_append, Array.length_toList]
      rw [ih']
      simp only [Nat.add_zero, List.getD_cons_zero] at h0
      simp [nStateOf, h0]
  simp only [glueIn, List.size_toArray]
  have := gen cs 0 (fun j hj => by simpa using h j hj)
  rwa [List.range_eq_range']

/-- A spec run keeps its states normalized, allowed or not. -/
theorem specOf_run_norm {DS : DesignCert} {sp : RefMapSpec} (hAS : admitsWB DS = true)
    (hside : specSideOK DS sp = true) : ∀ (u : List (Theory.Ev Nat (List Int))) (s : StateM),
      SpecNorm sp s → SpecNorm sp ((specOf DS sp).run s u)
  | [], _, h => h
  | (c, rs) :: u, s, h => by
      simp only [Theory.Spec.run]
      apply specOf_run_norm hAS hside u
      simp only [specOf]
      split
      · rename_i ch _
        exact specStep_norm hAS hside h ch rs
      · exact h

/-- The map's spec: E's record with the glue's `alpha` outputs. -/
def piSpec (ps : ProdSpec) : RefMapSpec := { ps.E.rm with alpha := ps.alpha }

theorem piOf_eq (DG : DesignCert) (ps : ProdSpec) (σ : Nat → StateM) :
    piOf DG ps σ = alphaSt (piSpec ps) (glueOuts DG ps σ) := rfl

theorem obl_false {σ : Asg} {R : RunPR} {t : PTarget} {φ : BVLogicalExpr} (hc : R.st.Consistent σ)
    (h : oblPR R t = some φ) (hU : φ.Unsat) (hA : R.invA.eval σ = true) (hE : R.enL.eval σ = true)
    (hK : R.rokL.eval σ = true) : ∃ bad, badPR R t = some bad ∧ bad.eval σ = false := by
  simp only [oblPR, Option.map_eq_some_iff] at h
  obtain ⟨bad, hbad, rfl⟩ := h
  refine ⟨bad, hbad, ?_⟩
  have := bad_false_of hc rfl hU
  rw [eval_conjE] at this
  simpa [hA, hE, hK] using this

theorem mem_initCs {init : List InitE} {k : Nat} {v : Int} :
    (k, v) ∈ initCs init ↔ init[k]? = some (InitE.cnst v) := by
  simp only [initCs, List.mem_filterMap, List.mem_zipIdx_iff_getElem?]
  constructor
  · rintro ⟨⟨e, k'⟩, he, hm⟩
    cases e with
    | cnst v' =>
      simp only [Option.some.injEq, Prod.mk.injEq] at hm
      obtain ⟨rfl, rfl⟩ := hm
      simpa using he
    | out0 _ => simp at hm
    | free => simp at hm
  · intro h
    exact ⟨(InitE.cnst v, k), by simpa using h, rfl⟩

/-- Literals of `(flop, value)` pairs on a state value: all true iff the state has those values. -/
theorem valLits_true {σ : Asg} {s : SVal} {st : StateM} (hr : SRel σ s (StateM.encStateM st)) :
    ∀ (qs : List (Nat × Int)) (ls : List BVLogicalExpr), qs.mapM (valLit s) = some ls →
      ((conjE ls).eval σ = true ↔ ∀ q ∈ qs, flopVal st.flops q.1 = some q.2)
  | [], ls, h => by simp only [List.mapM_nil, Option.pure_def, Option.some.injEq] at h; subst h; simp [conjE]
  | q :: qs, ls, h => by
      simp only [List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨x, hx, rest, hrest, rfl⟩ := h
      rw [conjE, eval_and, valLit_sound hr hx, Bool.and_eq_true, valLits_true hr qs rest hrest]
      simp

theorem initC_of_lits {c : CompS} {st : StateM} (h : ∀ q ∈ initCs c.init, flopVal st.flops q.1 = some q.2) :
    InitC c st := by
  intro k v hk
  have := h (k, v) (mem_initCs.mpr hk)
  simp only [flopVal, Option.map_eq_some_iff] at this
  obtain ⟨b, hb, hv⟩ := this
  exact ⟨b, hb, hv⟩

theorem lits_of_initC {c : CompS} {st : StateM} (h : InitC c st) :
    ∀ q ∈ initCs c.init, flopVal st.flops q.1 = some q.2 := by
  rintro ⟨k, v⟩ hq
  obtain ⟨b, hb, hv⟩ := h k v (mem_initCs.mp hq)
  simp [flopVal, hb, hv]

section
variable {DSs : List DesignCert} {RSs : List Stepper} {DE DG : DesignCert} {RE RG : Stepper}
  {ps : ProdSpec} {pfB : ByteArray} {pfS : List (List ByteArray)}

/-- The free product state's variables, for a concrete state of the declared shape. -/
theorem stateVars_rel {σa : Asg} {σ : Nat → StateM}
    (hmd : ∀ i, i < ps.comps.length → (ps.comps.getD i default).LS.mds = [])
    (hN : ∀ i, i < ps.comps.length → SpecNorm (ps.comps.getD i default).rm (σ i))
    (ha : AgreeAt σa 0 (xsFrom σ 0 ps.comps)) :
    (xsFrom σ 0 ps.comps).length = nStateOf ps.comps
    ∧ ∀ i, i < ps.comps.length → SRel σa (σVof ps.comps i) (StateM.encStateM (σ i)) := by
  have hm : ∀ i, i < ps.comps.length → StMatches (ps.comps.getD i default).LS (σ i) :=
    fun i hi => stMatches_of_specSt (sp := (ps.comps.getD i default).rm) (hmd i hi) (hN i hi).1
  obtain ⟨hl, hag⟩ := xsFrom_agree ps.comps 0 0 (fun j hj => by simpa using hm j hj) hmd ha
  refine ⟨hl, fun i hi => ?_⟩
  have := hag i hi
  simp only [Nat.zero_add] at this
  exact stateVar_rel (hm i hi) this

/-- **The product check is sound**: a passed check gives `ProdRefFacts`. -/
theorem runProdRefOf_sound
    (hrS : ∀ i, i < ps.comps.length →
      MemResidual (DSs.getD i default) (RSs.getD i stepNone) ∧ admitsWB (DSs.getD i default) = true)
    (hrE : MemResidual DE RE) (hAE : admitsWB DE = true) (hrG : MemResidual DG RG) (hAG : admitsWB DG = true)
    (h : runProdRefOf DSs RSs DE DG RE RG ps pfB pfS = true) : ProdRefFacts DSs DE DG ps := by
  obtain ⟨hside, ⟨stB, φB, hbrun, hbsc, hbU⟩, hall⟩ := pr_parts h
  obtain ⟨hcs, hEside, hEmd, hgside, halen, hgroups, hents, hdec⟩ := side_parts hside
  have hmd : ∀ i, i < ps.comps.length → (ps.comps.getD i default).LS.mds = [] := fun i hi => (hcs i hi).2
  refine ⟨?_, ?_⟩
  -- the base
  · intro σ hσ
    have hN : ∀ i, i < ps.comps.length → SpecNorm (ps.comps.getD i default).rm (σ i) := fun i hi => (hσ i hi).1
    unfold baseRunPR at hbrun
    split at hbrun
    · cases hbrun
    · rename_i lsA hlsA
      split at hbrun
      · cases hbrun
      · rename_i soA st hg
        split at hbrun
        · rename_i lA invA cls hlA hinv hcls
          split at hbrun
          · rename_i els hels
            simp only [Except.ok.injEq, Prod.mk.injEq] at hbrun
            obtain ⟨rfl, rfl⟩ := hbrun
            have hx0 := glueRunS_extends hg
            have hxl : (xsFrom σ 0 ps.comps).length = st.base := by
              rw [← hx0.1]
              exact xsFrom_length ps.comps 0 (fun j hj => by
                rw [Nat.zero_add]; exact stMatches_of_specSt (sp := (ps.comps.getD j default).rm) (hmd j hj) (hN j hj).1)
                hmd
            obtain ⟨hc, hag⟩ := extendSt_agree hxl hbsc
            obtain ⟨-, hV⟩ := stateVars_rel hmd hN hag
            have hlA' := glueLeaves_sound (st := σ) (fun i hi => ⟨σVof ps.comps i, by simp [hi], hV i hi⟩)
              (fun i hi => specNorm_size (hN i hi)) hlsA
            have hso := glueRunS_sound hrG hAG hgside hc hg (.refl _) hlA'
              (glueIn_size (fun i hi => specNorm_size (hN i hi)))
            have hso' : SRel _ soA (encBVs (glueOuts DG ps σ)) := hso
            obtain ⟨hpN, hpR⟩ := alphaSt_norm (sp := piSpec ps) hso' hlA
            -- the components' init literals hold
            have hcl : (conjE cls).eval (extendSt (xsFrom σ 0 ps.comps).toArray st) = true := by
              simp only [compInitLits, Option.map_eq_some_iff] at hcls
              obtain ⟨lss, hlss, rfl⟩ := hcls
              rw [eval_conjE, List.all_eq_true]
              intro x hx
              obtain ⟨ls, hls, hxls⟩ := List.mem_flatten.mp hx
              -- the component this list belongs to
              have : ∀ (ks : List Nat) (lss : List (List BVLogicalExpr)), (∀ i ∈ ks, i < ps.comps.length) →
                  ks.mapM (fun i => (initCs (ps.comps.getD i default).init).mapM (valLit (σVof ps.comps i))) = some lss →
                  ∀ ls ∈ lss, (conjE ls).eval (extendSt (xsFrom σ 0 ps.comps).toArray st) = true := by
                intro ks
                induction ks with
                | nil => intro lss _ h; simp at h; subst h; simp
                | cons i ks ih =>
                  intro lss hks h ls hls
                  simp only [List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
                    Option.some.injEq] at h
                  obtain ⟨l0, hl0, rest, hrest, rfl⟩ := h
                  rcases List.mem_cons.mp hls with rfl | hls
                  · have hi := hks i (List.mem_cons_self ..)
                    exact (valLits_true (hV i hi) _ _ hl0).mpr (lits_of_initC (hσ i hi).2)
                  · exact ih rest (fun j hj => hks j (List.mem_cons_of_mem _ hj)) hrest ls hls
              have hls' := this _ lss (fun i hi => List.mem_range.mp hi) hlss ls hls
              rw [eval_conjE, List.all_eq_true] at hls'
              exact hls' x hxls
            have hb := bad_false_of hc rfl hbU
            rw [eval_conjE] at hb
            simp only [List.all_cons, List.all_nil, Bool.and_true, hcl, Bool.true_and, eval_not,
              Bool.not_eq_false'] at hb
            rw [eval_conjE] at hb
            simp only [List.all_cons, Bool.and_eq_true] at hb
            obtain ⟨hinvA, hels'⟩ := hb
            refine ⟨⟨hN, ?_⟩, ?_⟩
            · rw [← propOf_sound hso' hinv]; exact hinvA
            · exact initC_of_lits ((valLits_true hpR _ _ hels).mp (by rw [eval_conjE]; exact hels'))
          · cases hbrun
        · cases hbrun
  -- a step
  · intro σ k r hP hen hG
    obtain ⟨hN, hinvP⟩ := hP
    cases hk : ps.ents[k]? with
    | none => rw [prodSpec_none hk] at hen; cases hen
    | some ent =>
    have hklt : k < ps.ents.length := (List.getElem?_eq_some_iff.mp hk).1
    obtain ⟨R, hR, hsc, hobl⟩ := hall k hklt
    obtain ⟨ent', chP, enP, oL, σnP, st1, enC, cu, st2, lsA, lsB, rks, soA, st3, soB, st4, lA, lB, invA, invB,
      hent, hchP, h1, h2, hA, hB, hrk, h3, h4, hlA, hlB, hiA, hiB, h5, hRen, hRrk, hRiA, hRiB, hRpi⟩ := runPR_parts hR
    rw [hk] at hent
    cases hent
    have hentm : ent ∈ ps.ents := List.mem_of_getElem? hk
    have hentOK := hents ent hentm
    -- the producer
    rcases hpc : ent.prod with ⟨i, c⟩
    have hiN : i < ps.comps.length := by
      cases ent with
      | solo i' c' => simp only [PEnt.prod, Prod.mk.injEq] at hpc; rw [← hpc.1]; exact hentOK
      | wire i' c' j' d' s' => simp only [PEnt.prod, Prod.mk.injEq] at hpc; rw [← hpc.1]; exact hentOK.2.1
    rw [hpc] at hchP h1 h2 hB hrk h5
    let ws := respWs (ps.comps.getD i default).specInW chP
    -- the assignment
    have x5 := eChainS_extends _ _ _ _ _ _ h5
    have x4 := (glueRunS_extends h4).trans x5
    have x3 := (glueRunS_extends h3).trans x4
    have x2 := (consS_extends h2).trans x3
    have x1 := (compStepS_extends h1).trans x2
    have hm : ∀ l, l < ps.comps.length → StMatches (ps.comps.getD l default).LS (σ l) :=
      fun l hl => stMatches_of_specSt (sp := (ps.comps.getD l default).rm) (hmd l hl) (hN l hl).1
    have hxsl := xsFrom_length ps.comps 0 (fun j hj => by rw [Nat.zero_add]; exact hm j hj) hmd
    let xs := xsFrom σ 0 ps.comps ++ (respBVs ws r).map pbvOf
    have hxl : xs.length = R.st.base := by
      rw [← x1.1]
      simp [xs, hxsl, respBVs_length, ws]
    obtain ⟨hc, hag⟩ := extendSt_agree hxl hsc
    rw [AgreeAt_append, Nat.zero_add, hxsl] at hag
    obtain ⟨-, hV⟩ := stateVars_rel hmd hN hag.1
    have hrL := resp_rel hag.2
    have hrW := respBVs_words ws r
    -- the producer's step
    obtain ⟨hcsI, -⟩ := hcs i hiN
    obtain ⟨hrSI, hASI⟩ := hrS i hiN
    obtain ⟨henP, hoL, hσnP⟩ := compStepS_sound hrSI hASI hcsI hc h1 x2 (hN i hiN).1 (hV i hiN) hrL hrW
    have hcomp_i : (compSpec DSs ps i).en (σ i) c = propBit (specOuts (DSs.getD i default) (ps.comps.getD i default).rm (σ i) chP []) chP.allow
        ∧ (compSpec DSs ps i).out (σ i) c = outVals (specOuts (DSs.getD i default) (ps.comps.getD i default).rm (σ i) chP []) chP.obsOut
        ∧ (compSpec DSs ps i).δ (σ i) c r = specStep (DSs.getD i default) (ps.comps.getD i default).rm (σ i) chP r := by
      refine ⟨?_, ?_, ?_⟩ <;> simp only [compSpec, specOf, CompS.rm, hchP]
    obtain ⟨o, ho⟩ : ∃ o, o = (prodSpec DSs ps).out σ k := ⟨_, rfl⟩
    have hoV : (chP.obsOut.map fun o => (specOuts (DSs.getD i default) (ps.comps.getD i default).rm (σ i) chP []).getD o default).map bv_uint = o := by
      rw [outVals_map, ho]
      cases ent with
      | solo i' c' =>
        simp only [PEnt.prod, Prod.mk.injEq] at hpc; obtain ⟨rfl, rfl⟩ := hpc
        rw [(prodSpec_solo (r := r) hk).2.1, hcomp_i.2.1]
      | wire i' c' j' d' s' =>
        simp only [PEnt.prod, Prod.mk.injEq] at hpc; obtain ⟨rfl, rfl⟩ := hpc
        rw [(prodSpec_wire (r := r) hk).2.1, hcomp_i.2.1]
    -- the consumer and the next product state
    obtain ⟨hen2, hnext, hnextN⟩ : (prodSpec DSs ps).en σ k = (enP.eval (extendSt xs.toArray R.st) && enC.eval (extendSt xs.toArray R.st))
        ∧ (∀ l, l < ps.comps.length → ∃ sv, (nextVs ps.comps i σnP cu)[l]? = some sv
            ∧ SRel (extendSt xs.toArray R.st) sv (StateM.encStateM ((prodSpec DSs ps).δ σ k r l)))
        ∧ (∀ l, l < ps.comps.length → SpecNorm (ps.comps.getD l default).rm ((prodSpec DSs ps).δ σ k r l)) := by
      have hnormI := specStep_norm hASI hcsI (hN i hiN) chP r
      cases ent with
      | solo i' c' =>
        simp only [PEnt.prod, Prod.mk.injEq] at hpc; obtain ⟨rfl, rfl⟩ := hpc
        simp only [consS, Except.ok.injEq, Prod.mk.injEq] at h2
        obtain ⟨rfl, rfl, rfl⟩ := h2
        obtain ⟨he1, -, hd1⟩ := prodSpec_solo (DSs := DSs) (σ := σ) (r := r) hk
        refine ⟨?_, fun l hl => ?_, fun l hl => ?_⟩
        · rw [he1, hcomp_i.1, henP]; simp [BVLogicalExpr.eval, BoolExpr.eval]
        · refine ⟨if l = i' then σnP else σVof ps.comps l, by simp [nextVs, hl], ?_⟩
          rw [hd1]
          by_cases hli : l = i'
          · subst hli; simp only [if_true, Theory.upd_same, hcomp_i.2.2]; exact hσnP
          · simp only [hli, if_false, Theory.upd_ne _ _ hli]; exact hV l hl
        · rw [hd1]
          by_cases hli : l = i'
          · subst hli; rw [Theory.upd_same, hcomp_i.2.2]; exact hnormI
          · rw [Theory.upd_ne _ _ hli]; exact hN l hl
      | wire i' c' j d srcs =>
        simp only [PEnt.prod, Prod.mk.injEq] at hpc; obtain ⟨rfl, rfl⟩ := hpc
        obtain ⟨hij, -, hjN⟩ := hentOK
        simp only [consS] at h2
        split at h2
        · rename_i chC cL hchC hcL
          split at h2
          · cases h2
          · rename_i enC' x2 σnC st2' h2'
            simp only [Except.ok.injEq, Prod.mk.injEq] at h2
            obtain ⟨rfl, rfl, rfl⟩ := h2
            obtain ⟨cB, hcB, hcW⟩ := wireFS_sound hoL hoV hrL hrW srcs cL hcL
            obtain ⟨hcsJ, -⟩ := hcs j hjN
            obtain ⟨hrSJ, hASJ⟩ := hrS j hjN
            obtain ⟨henC, -, hσnC⟩ := compStepS_sound hrSJ hASJ hcsJ hc h2' x3 (hN j hjN).1 (hV j hjN) hcB hcW
            have hcomp_j : (compSpec DSs ps j).en (σ j) d = propBit (specOuts (DSs.getD j default) (ps.comps.getD j default).rm (σ j) chC []) chC.allow
                ∧ (compSpec DSs ps j).δ (σ j) d (wireF srcs o r) = specStep (DSs.getD j default) (ps.comps.getD j default).rm (σ j) chC (wireF srcs o r) := by
              refine ⟨?_, ?_⟩ <;> simp only [compSpec, specOf, CompS.rm, hchC]
            have hnormJ := specStep_norm hASJ hcsJ (hN j hjN) chC (wireF srcs o r)
            obtain ⟨he1, ho1, hd1⟩ := prodSpec_wire (DSs := DSs) (σ := σ) (r := r) hk
            have hoo : (compSpec DSs ps i').out (σ i') c' = o := by rw [ho, ho1]
            rw [hoo] at hd1
            refine ⟨?_, fun l hl => ?_, fun l hl => ?_⟩
            · rw [he1, hcomp_i.1, hcomp_j.1, henP, henC]
            · refine ⟨if l = i' then σnP else if l = j then σnC else σVof ps.comps l, by simp [nextVs, hl], ?_⟩
              rw [hd1]
              by_cases hli : l = i'
              · subst hli
                have hlj : l ≠ j := hij
                simp only [if_true, Theory.upd_ne _ _ hlj, Theory.upd_same, hcomp_i.2.2]; exact hσnP
              · by_cases hlj : l = j
                · subst hlj; simp only [hli, if_false, if_true, Theory.upd_same, hcomp_j.2]; exact hσnC
                · simp only [hli, hlj, if_false, Theory.upd_ne _ _ hlj, Theory.upd_ne _ _ hli]; exact hV l hl
            · rw [hd1]
              by_cases hlj : l = j
              · subst hlj; rw [Theory.upd_same, hcomp_j.2]; exact hnormJ
              · rw [Theory.upd_ne _ _ hlj]
                by_cases hli : l = i'
                · subst hli; rw [Theory.upd_same, hcomp_i.2.2]; exact hnormI
                · rw [Theory.upd_ne _ _ hli]; exact hN l hl
        · cases h2
    -- the glue on both states
    have hsizeA : ∀ l, l < ps.comps.length → (σ l).flops.size = (ps.comps.getD l default).LS.fws.length :=
      fun l hl => specNorm_size (hN l hl)
    have hsizeB : ∀ l, l < ps.comps.length → ((prodSpec DSs ps).δ σ k r l).flops.size = (ps.comps.getD l default).LS.fws.length :=
      fun l hl => specNorm_size (hnextN l hl)
    have hlsA := glueLeaves_sound (st := σ) (fun l hl => ⟨σVof ps.comps l, by simp [hl], hV l hl⟩) hsizeA hA
    have hlsB := glueLeaves_sound hnext hsizeB hB
    have hsoA : SRel _ soA (encBVs (glueOuts DG ps σ)) :=
      glueRunS_sound hrG hAG hgside hc h3 x4 hlsA (glueIn_size hsizeA)
    have hsoB : SRel _ soB (encBVs (glueOuts DG ps ((prodSpec DSs ps).δ σ k r))) :=
      glueRunS_sound hrG hAG hgside hc h4 x5 hlsB (glueIn_size hsizeB)
    obtain ⟨hpNA, hpRA⟩ := alphaSt_norm (sp := piSpec ps) hsoA hlA
    obtain ⟨hpNB, hpRB⟩ := alphaSt_norm (sp := piSpec ps) hsoB hlB
    -- E's events
    have hdecOK : (ps.dec.getD k []).all obsOK = true := by
      cases hd : ps.dec[k]? with
      | none => simp [List.getD_eq_getElem?_getD, hd]
      | some ds => simp only [List.getD_eq_getElem?_getD, hd, Option.getD_some]; exact hdec ds (List.mem_of_getElem? hd)
    obtain ⟨hrecs, hσe⟩ := eChainS_sound hrE hAE hEside hc hoL hoV hrL hrW (ps.dec.getD k []) st4 (leafState lA)
      (piOf DG ps σ) R.recs R.σe R.st hdecOK h5 (.refl _) hpNA.1 hpRA
    -- the common literals hold
    have hiA : R.invA.eval (extendSt xs.toArray R.st) = true := by
      rw [hRiA, propOf_sound hsoA hiA]; exact hinvP
    have hiE : R.enL.eval (extendSt xs.toArray R.st) = true := by
      rw [hRen]
      have : (prodSpec DSs ps).en σ k = true := hen
      rw [hen2] at this
      simp only [BVLogicalExpr.eval, BoolExpr.eval, Gate.eval] at this ⊢
      exact this
    have hiK : R.rokL.eval (extendSt xs.toArray R.st) = true := by
      rw [hRrk]; exact rokLits_true hrL hrW _ rks hrk hG
    have bad := fun t ht => (hobl t ht).elim fun φ hφ => obl_false hc hφ.1 hφ.2 hiA hiE hiK
    -- every E event allowed and presenting its words
    have hlen : R.recs.length = (ps.dec.getD k []).length := by
      have gen : ∀ (recs : List ERec) (s : StateM) (ds : List DecE), ERecsOK (extendSt xs.toArray R.st) DE ps.E.rm o r recs s ds →
          recs.length = ds.length := by
        intro recs
        induction recs with
        | nil => intro s ds h; cases ds with | nil => rfl | cons _ _ => simp [ERecsOK] at h
        | cons rc rs ih =>
          intro s ds h
          cases ds with
          | nil => simp [ERecsOK] at h
          | cons d ds => obtain ⟨_, _, _, _, h'⟩ := h; simp [ih _ _ h']
      exact gen _ _ _ hrecs
    have hrecOK : ∀ rc ∈ R.recs, rc.al.eval (extendSt xs.toArray R.st) = true
        ∧ (conjE rc.obs).eval (extendSt xs.toArray R.st) = true := by
      intro rc hrc
      obtain ⟨m, hm, rfl⟩ := List.getElem_of_mem hrc
      have hmd : m < (ps.dec.getD k []).length := by rw [← hlen]; exact hm
      have hta : PTarget.allow m ∈ targetsPR ps k := by
        simp only [targetsPR, List.mem_append, List.mem_flatMap, List.mem_range]
        exact Or.inl (Or.inr ⟨m, hmd, by simp⟩)
      have hto : PTarget.obs m ∈ targetsPR ps k := by
        simp only [targetsPR, List.mem_append, List.mem_flatMap, List.mem_range]
        exact Or.inl (Or.inr ⟨m, hmd, by simp⟩)
      obtain ⟨b1, hb1, hv1⟩ := bad _ hta
      obtain ⟨b2, hb2, hv2⟩ := bad _ hto
      simp only [badPR, List.getElem?_eq_getElem hm, Option.map_some, Option.some.injEq] at hb1 hb2
      subst hb1; subst hb2
      simp only [eval_not, Bool.not_eq_false'] at hv1 hv2
      exact ⟨hv1, hv2⟩
    obtain ⟨hvalid, hannot⟩ := eRecs_facts R.recs _ _ hrecs hrecOK
    -- the end state
    have hend : piOf DG ps ((prodSpec DSs ps).δ σ k r) = (specOf DE ps.E.rm).run (piOf DG ps σ) (eEvs (ps.dec.getD k []) o r) := by
      apply specNorm_ext (sp := ps.E.rm) hpNB (specOf_run_norm hAE hEside _ _ hpNA)
      intro f hf
      obtain ⟨g, hg, hfg⟩ := hgroups f hf
      have htc : PTarget.comm g ∈ targetsPR ps k := by
        simp only [targetsPR, List.mem_append, List.mem_map]
        exact Or.inr ⟨g, hg, rfl⟩
      obtain ⟨b, hb, hv⟩ := bad _ htc
      simp only [badPR, Option.map_eq_some_iff] at hb
      obtain ⟨φg, hφg, rfl⟩ := hb
      simp only [eval_not, Bool.not_eq_false'] at hv
      rw [← hRpi] at hpRB
      exact groupLit_sound hpRB hσe g φg hφg hv f hfg
    have hdecEq : decOf DSs ps σ (k, r) = eEvs (ps.dec.getD k []) o r := by
      simp only [decOf, eEvs, ho]
    refine ⟨⟨hnextN, ?_⟩, ?_, ?_, ?_⟩
    · -- the invariant after the event
      obtain ⟨b, hb, hv⟩ := bad _ (by simp [targetsPR] : PTarget.pres ∈ targetsPR ps k)
      simp only [badPR, Option.some.injEq] at hb
      subst hb
      simp only [eval_not, Bool.not_eq_false'] at hv
      rw [hRiB, propOf_sound hsoB hiB] at hv
      exact hv
    · rw [hdecEq]; exact hvalid
    · rw [hdecEq]; exact hend
    · rw [hdecEq, hannot, ← ho]; rfl

end

/-! ## The check on every route, and what a verdict states -/

/-- The product check, every certificate run on route `r` (`Sym.Sim`: fp, ir or vc). -/
def runProdRefOn (r : Sim) (DSs : List DesignCert) (DE DG : DesignCert) (ps : ProdSpec)
    (pfB : ByteArray) (pfS : List (List ByteArray)) : Bool :=
  DSs.length == ps.comps.length && DSs.all admitsWB && admitsWB DE && admitsWB DG &&
    match DSs.mapM r.stepper, r.stepper DE, r.stepper DG with
    | some RSs, some RE, some RG => runProdRefOf DSs RSs DE DG RE RG ps pfB pfS
    | _, _, _ => false

/-- Some proofs pass the product check on route `r`: the statement an emitted F1 file assumes
(`sym_refmap prodref ... emit:f1:`). -/
def ProdRefCheckedOn (r : Sim) (DSs : List DesignCert) (DE DG : DesignCert) (ps : ProdSpec) : Prop :=
  ∃ pfB pfS, runProdRefOn r DSs DE DG ps pfB pfS = true

/-- What every product verdict says, the route left out. -/
def ProdRefPasses (DSs : List DesignCert) (DE DG : DesignCert) (ps : ProdSpec) : Prop :=
  ∃ (RSs : List Stepper) (RE RG : Stepper) (pfB : ByteArray) (pfS : List (List ByteArray)),
    (∀ i, i < ps.comps.length →
      MemResidual (DSs.getD i default) (RSs.getD i stepNone) ∧ admitsWB (DSs.getD i default) = true)
    ∧ MemResidual DE RE ∧ admitsWB DE = true ∧ MemResidual DG RG ∧ admitsWB DG = true
    ∧ runProdRefOf DSs RSs DE DG RE RG ps pfB pfS = true

theorem mapM_getD_some {f : DesignCert → Option Stepper} :
    ∀ {l : List DesignCert} {l' : List Stepper}, l.mapM f = some l' →
      ∀ i, i < l.length → f (l.getD i default) = some (l'.getD i stepNone)
  | [], _, _, i, hi => by simp at hi
  | x :: xs, l', h, i, hi => by
      simp only [List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff, Option.pure_def,
        Option.some.injEq] at h
      obtain ⟨y, hy, ys, hys, rfl⟩ := h
      cases i with
      | zero => simpa using hy
      | succ i => simpa using mapM_getD_some hys i (by simpa using hi)

theorem ProdRefCheckedOn.passes {r : Sim} {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (h : ProdRefCheckedOn r DSs DE DG ps) : ProdRefPasses DSs DE DG ps := by
  obtain ⟨pfB, pfS, h⟩ := h
  unfold runProdRefOn at h
  simp only [Bool.and_eq_true, beq_iff_eq, List.all_eq_true] at h
  obtain ⟨⟨⟨⟨hlen, hA⟩, hAE⟩, hAG⟩, hr⟩ := h
  split at hr
  · rename_i RSs RE RG hS hE hG
    refine ⟨RSs, RE, RG, pfB, pfS, fun i hi => ?_, Sim.stepper_sound hE, hAE, Sim.stepper_sound hG, hAG, hr⟩
    have hi' : i < DSs.length := by omega
    refine ⟨Sim.stepper_sound (mapM_getD_some hS i hi'), hA _ ?_⟩
    simp [List.getD_eq_getElem?_getD, List.getElem?_eq_getElem hi', List.getElem_mem]
  · cases hr

theorem ProdRefPasses.facts {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (h : ProdRefPasses DSs DE DG ps) : ProdRefFacts DSs DE DG ps := by
  obtain ⟨RSs, RE, RG, pfB, pfS, hrS, hrE, hAE, hrG, hAG, hc⟩ := h
  exact runProdRefOf_sound hrS hrE hAE hrG hAG hc

/-- **A product verdict as a guarded refinement with outputs.** -/
noncomputable def ProdRefPasses.toRef {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (h : ProdRefPasses DSs DE DG ps) :
    Theory.SpecRefinesOG (prodSpec DSs ps) (specOf DE ps.E.rm) (P1Of DG ps) (GOf ps) :=
  h.facts.toRef

/-- **A run of the product, through a product verdict.** A run refining the product from a state
whose components are of their shapes and meet their `init` constants, all of whose events keep the
response bounds, refines E through the map, from a state that meets E's `init` constants; and up to
every cycle, its events mapped by `obOf` with E's channels outside `vis` hidden are a hidden trace of
E from there. -/
theorem prodRef_exec {DSs : List DesignCert} {DE DG : DesignCert} {ps : ProdSpec}
    (hP : ProdRefPasses DSs DE DG ps) {X : Theory.Exec (Nat → StateM) Nat (List Int)}
    (hX : X.Refines (prodSpec DSs ps))
    (h0 : ∀ i, i < ps.comps.length →
      SpecNorm (ps.comps.getD i default).rm (X.arch X.R0 i) ∧ InitC (ps.comps.getD i default) (X.arch X.R0 i))
    (hG : X.Admitted (GOf ps)) :
    (Theory.Exec.mapG hP.toRef X).Refines (specOf DE ps.E.rm)
    ∧ InitC ps.E (piOf DG ps (X.arch X.R0))
    ∧ ∀ (vis : Nat → Bool) (n : Nat), (specOf DE ps.E.rm).HTrace vis (piOf DG ps (X.arch X.R0))
        (((prodSpec DSs ps).annot (X.arch X.R0) (X.upTo n)).flatMap fun e =>
          Theory.hideA vis (obOf ps e.1 e.2.1 e.2.2)) := by
  have hb := hP.facts.base _ h0
  refine ⟨Theory.Exec.mapG_refines hP.toRef hX hb.1 hG, hb.2, fun vis n => ?_⟩
  exact Theory.Exec.mapG_htrace hP.toRef hX hb.1 hG vis n

/-! ## A wired system's schedule as product channels -/

/-- The product channels of a schedule (`Check.refmap_wireN`), as data: each entry's slots read as
their channels. -/
def schedEnts (L : Nat → LeafR) (sched : List SchedE) : List PEnt :=
  sched.map fun e => match e with
    | .solo i s => .solo i ((((L i).sp.slots[s]?).map (·.chan)).getD 0)
    | .wire i s j t f =>
        .wire i ((((L i).sp.slots[s]?).map (·.chan)).getD 0) j ((((L j).sp.slots[t]?).map (·.chan)).getD 0) f

/-- **The schedule's product channels are `schedEnts`'s**, when every producer slot exists. -/
theorem schedPD_eq {L : Nat → LeafR} {sched : List SchedE}
    (hs : ∀ e ∈ sched, match e with
      | .solo i s | .wire i s _ _ _ => ((L i).sp.slots[s]?).isSome) :
    schedPD L sched = fun k => ((schedEnts L sched)[k]?).map PEnt.pd := by
  funext k
  simp only [schedPD, schedEnts, List.getElem?_map]
  cases hk : sched[k]? with
  | none => rfl
  | some e =>
    have he := hs e (List.mem_of_getElem? hk)
    cases e with
    | solo i s =>
      simp only at he
      obtain ⟨sl, hsl⟩ := Option.isSome_iff_exists.mp he
      simp [hsl, PEnt.pd]
    | wire i s j t f =>
      simp only at he
      obtain ⟨sl, hsl⟩ := Option.isSome_iff_exists.mp he
      simp [hsl, PEnt.pd]

end HDLProof.Check
