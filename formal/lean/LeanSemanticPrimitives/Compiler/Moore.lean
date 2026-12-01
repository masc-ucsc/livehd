/-
# Moore designs: outputs that no input reaches in the same step

A closed loop (`cert_run`, `HDLProof/Run/Loop`) decides each cycle's inputs from the outputs
before the edge: it evaluates the outputs with a guess of the inputs, answers the bus requests
from them, and then takes the step with the final inputs. For a design in which an output depends
on an input in the same step (a Mealy design), the final inputs can change the outputs the host
decided on, so the loop evaluates the outputs again with them and stops (`mealy`) when they
differ. For a MOORE design, where no output depends on an input in the same step, the outputs are
those of the state alone: one evaluation of the outputs, then one step with the final inputs.

* `isMoore D`: a check on the certificate's graph. A slot is TAINTED when its value may depend on
  an input in the same step: a source that reads an input (an `input`, and a `flopQAsync`, whose
  value reads its asynchronous reset input), and a node that reads a tainted slot (or a slot not
  before it, which no certificate the direct check accepts has). The design is Moore when no
  output's slot is tainted. `inputTaint` computes the taint in one pass; the check verifies it
  (`taintCovers`: every input-reading source is tainted, every untainted node reads only untainted
  slots), so its proof does not depend on how the taint was computed.
* `isMoore_sound`: when the check holds, `interpretDesign`'s outputs do not depend on the inputs:
  `(interpretDesign D e i s).outputs = (interpretDesign D e i' s).outputs` for every edge vector,
  inputs `i`, `i'` and state `s`. No other hypothesis: the traversal keeps two environments that
  agree on the untainted slots agreeing (`evalGraphG_agreeOn`), whatever order the nodes read.
* `coneOutputs D (conePlan D)`: the outputs evaluated on the output cone alone. The cone (the
  slots the outputs read through nodes, sources included) is computed backwards over the nodes
  (`outCone`) and verified (`coneClosed`); its plan lists its sources and its nodes in order. The
  evaluation writes the cone's sources, then its nodes, in order, into an array of the design's
  slots, each node as `interpretDesign` evaluates it, and reads the outputs; when the cone does not
  check, it is `interpretDesign`'s outputs. `coneOutputs_eq`: they are `interpretDesign D`'s
  outputs at every edge vector, input and state, with no hypothesis. Its cost is the cone's and one
  array of the slots, not a step: the routes that have no output evaluation of their own peek with
  it (`moorePeekOf`; `irEngine_moore_sound`, `irRawEngine_moore_sound`, `refEngine_moore_sound`).
  A design whose outputs are registers has a cone of no nodes. `ConePlan.cheap`: a cone of at most
  1/32 of the nodes, the size below which a driver uses it (each cone node is evaluated by the
  reference operators, `eval_op_cert`, slower than a route's own step).

Mathlib-free; every theorem is in the axiom gate (`#audit_axioms`, at the end).
-/
import LeanSemanticPrimitives.Compiler.Engine
import LeanSemanticPrimitives.Projection.AxiomGate

namespace Compiler
namespace Moore

open GraphRefine

/-! ## Two traversals that agree on a set of slots -/

/-- Two traversals (of graphs `G1` and `G2`, from environments `e1` and `e2`) agree on every slot
of a set `P` when the environments do, and each slot of `P` evaluates alike in the two graphs from
environments that agree on `P`. -/
theorem evalGraphG_agreeOn {V : Type} [NodeSemantics V] (G1 G2 : GraphCert) (P : Nat → Prop)
    (hn : ∀ n, P n → ∀ e1 e2 : Nat → V, (∀ m, P m → e1 m = e2 m) →
      evalNodeG G1 e1 n = evalNodeG G2 e2 n) :
    ∀ (ns : List Nat) (e1 e2 : Nat → V), (∀ m, P m → e1 m = e2 m) →
      ∀ m, P m → evalGraphG ns G1 e1 m = evalGraphG ns G2 e2 m
  | [], _, _, h, m, hm => h m hm
  | n :: ns, e1, e2, h, m, hm => by
    show evalGraphG ns G1 (envSetG e1 n (evalNodeG G1 e1 n)) m =
      evalGraphG ns G2 (envSetG e2 n (evalNodeG G2 e2 n)) m
    refine evalGraphG_agreeOn G1 G2 P hn ns _ _ ?_ m hm
    intro m' hm'
    simp only [envSetG]
    by_cases hmn : m' = n
    · subst hmn
      simp only [↓reduceIte]
      exact hn m' hm' e1 e2 h
    · simp only [hmn, ↓reduceIte]
      exact h m' hm'

theorem toGraphCert_nodes (D : DesignCert) (n : Nat) :
    D.toGraphCert.nodes n = (D.nodeAt? n).map fun c =>
      { nid := n, op := c.op, width := c.width, deps := c.deps.toList } := rfl

theorem nodeAt?_some {D : DesignCert} {n : Nat} {c : DenseNodeCert} (h : D.nodeAt? n = some c) :
    D.sources.size ≤ n ∧ D.nodes[n - D.sources.size]? = some c := by
  unfold DesignCert.nodeAt? at h
  by_cases hs : n < D.sources.size
  · rw [ite_eq_left hs] at h; cases h
  · rw [ite_eq_right hs] at h
    exact ⟨Nat.le_of_not_lt hs, h⟩

/-- Node slot `n` evaluates alike from environments that agree on its operands. -/
theorem evalNodeG_of_deps {D : DesignCert} (n : Nat) (e1 e2 : Nat → CertVal)
    (hnone : D.nodeAt? n = none → e1 n = e2 n)
    (hdeps : ∀ c, D.nodeAt? n = some c → ∀ d ∈ c.deps.toList, e1 d = e2 d) :
    evalNodeG D.toGraphCert e1 n = evalNodeG D.toGraphCert e2 n := by
  unfold evalNodeG
  rw [toGraphCert_nodes]
  cases hna : D.nodeAt? n with
  | none => exact hnone hna
  | some c =>
    show NodeSemantics.interpOp c.op c.width (c.deps.toList.map e1) =
      NodeSemantics.interpOp c.op c.width (c.deps.toList.map e2)
    rw [List.map_congr_left (hdeps c hna)]

/-! ## The check -/

/-- A source whose value a step reads from the inputs: an input, and a flop with an asynchronous
reset (its value is the reset value while its reset input is asserted, `sourceValue`). -/
def readsInput : SourceDesc → Bool
  | .input .. => true
  | .flopQAsync .. => true
  | _ => false

theorem sourceValue_inputs {sd : SourceDesc} (h : readsInput sd = false) (i i' : RuntimeInput)
    (s : RuntimeState) : sourceValue i s sd = sourceValue i' s sd := by
  cases sd <;> first | rfl | simp [readsInput] at h

/-- Whether slot `k` may depend on an input in the same step; a slot past the array is. -/
@[inline] def tainted (t : Array Bool) (k : Nat) : Bool := t.getD k true

/-- The taint of every slot, in one pass over the nodes: a source's is whether it reads an input;
a node's whether it reads a tainted slot or one not before it (none in a certificate whose nodes
read only earlier slots). -/
def inputTaint (D : DesignCert) : Array Bool :=
  D.nodes.foldl (fun t c => t.push (c.deps.any (tainted t))) (D.sources.map readsInput)

/-- `t` covers every way an input reaches a slot in a step: each source that reads an input is
tainted, and an untainted node reads only untainted slots. -/
def taintCovers (D : DesignCert) (t : Array Bool) : Bool :=
  (List.range D.sources.size).all (fun k =>
      tainted t k || !readsInput (D.sources[k]?.getD (.const 0 0))) &&
    (List.range D.nodes.size).all (fun j =>
      tainted t (D.sources.size + j) || (D.nodes[j]?.getD default).deps.all (fun d => !tainted t d))

/-- No output's slot is tainted. -/
def outputsClean (D : DesignCert) (t : Array Bool) : Bool :=
  D.outputs.all fun o => !tainted t o.slot

def isMooreWith (D : DesignCert) (t : Array Bool) : Bool :=
  taintCovers D t && outputsClean D t

/-- **The design is Moore**: no output depends on an input in the same step (module header). -/
def isMoore (D : DesignCert) : Bool :=
  isMooreWith D (inputTaint D)

/-- The first output an input reaches in the same step (for a driver's note), if any. -/
def mealyOutput? (D : DesignCert) : Option Nat :=
  let t := inputTaint D
  (List.range D.outputs.size).find? fun k => tainted t ((D.outputs[k]?.map (·.slot)).getD 0)

section
variable {D : DesignCert} {t : Array Bool}

theorem taintCovers_src (h : taintCovers D t = true) {k : Nat} {sd : SourceDesc}
    (hk : D.sources[k]? = some sd) (hu : tainted t k = false) : readsInput sd = false := by
  unfold taintCovers at h
  simp only [Bool.and_eq_true, List.all_eq_true, List.mem_range] at h
  have hlt : k < D.sources.size := by
    obtain ⟨hlt, -⟩ := Array.getElem?_eq_some_iff.mp hk
    exact hlt
  have := h.1 k hlt
  rw [hk, hu] at this
  simpa using this

theorem taintCovers_node (h : taintCovers D t = true) {j : Nat} {c : DenseNodeCert}
    (hj : D.nodes[j]? = some c) (hu : tainted t (D.sources.size + j) = false) :
    ∀ d ∈ c.deps.toList, tainted t d = false := by
  unfold taintCovers at h
  simp only [Bool.and_eq_true, List.all_eq_true, List.mem_range] at h
  have hlt : j < D.nodes.size := by
    obtain ⟨hlt, -⟩ := Array.getElem?_eq_some_iff.mp hj
    exact hlt
  have := h.2 j hlt
  rw [hj, hu] at this
  simp only [Option.getD_some, Bool.false_or, Array.all_eq_true_iff_forall_mem,
    Bool.not_eq_eq_eq_not, Bool.not_true] at this
  intro d hd
  exact this d (Array.mem_toList_iff.mp hd)

/-- The traversal from two input vectors agrees on every untainted slot. -/
theorem evalGraphG_untainted (hc : taintCovers D t = true) (i i' : RuntimeInput) (s : RuntimeState) :
    ∀ m, tainted t m = false →
      evalGraphG D.toGraphCert.topo D.toGraphCert (srcEnv D i s) m =
        evalGraphG D.toGraphCert.topo D.toGraphCert (srcEnv D i' s) m := by
  apply evalGraphG_agreeOn _ _ (fun m => tainted t m = false)
  · intro n hn e1 e2 h
    apply evalNodeG_of_deps n e1 e2 (fun _ => h n hn)
    intro c hc' d hd
    obtain ⟨hS, hj⟩ := nodeAt?_some hc'
    have hn' : tainted t (D.sources.size + (n - D.sources.size)) = false := by
      rw [Nat.add_sub_cancel' hS]; exact hn
    exact h d (taintCovers_node hc hj hn' d hd)
  · intro m hm
    unfold srcEnv
    cases hk : D.sources[m]? with
    | none => rfl
    | some sd => exact sourceValue_inputs (taintCovers_src hc hk hm) i i' s

theorem isMooreWith_sound (h : isMooreWith D t = true) (e : ClockEdges) (i i' : RuntimeInput)
    (s : RuntimeState) : (interpretDesign D e i s).outputs = (interpretDesign D e i' s).outputs := by
  unfold isMooreWith at h
  simp only [Bool.and_eq_true] at h
  obtain ⟨hc, ho⟩ := h
  unfold outputsClean at ho
  rw [Array.all_eq_true_iff_forall_mem] at ho
  simp only [interpretDesign]
  apply Array.map_congr_left
  intro o hoi
  have hu : tainted t o.slot = false := by simpa using ho o hoi
  rw [evalGraphG_untainted hc i i' s o.slot hu]

end

/-- **A Moore design's outputs do not depend on the inputs**: when `isMoore D` holds,
`interpretDesign D`'s outputs are the same for any two input vectors, at every edge vector and
state. -/
theorem isMoore_sound {D : DesignCert} (h : isMoore D = true) (e : ClockEdges) (i i' : RuntimeInput)
    (s : RuntimeState) : (interpretDesign D e i s).outputs = (interpretDesign D e i' s).outputs :=
  isMooreWith_sound h e i i' s

/-! ## The output cone, evaluated alone -/

/-- Put slot `d` in the cone when it is a slot of the design (a source or a node). -/
@[inline] def markSlot (D : DesignCert) (c : Array Bool) (d : Nat) : Array Bool :=
  if d < D.numSlots then c.set! d true else c

/-- Nodes `j - 1` down to `0`: a node in the cone puts the slots it reads in. -/
def coneBack (D : DesignCert) : Nat → Array Bool → Array Bool
  | 0, c => c
  | j + 1, c =>
    coneBack D j (if c.getD (D.sources.size + j) false then
      (D.nodes[j]?.getD default).deps.foldl (markSlot D) c else c)

/-- The slots the outputs read, through nodes (sources and nodes): each output's slot, then
backwards over the nodes. -/
def outCone (D : DesignCert) : Array Bool :=
  coneBack D D.nodes.size (D.outputs.foldl (fun c o => markSlot D c o.slot)
    (Array.replicate D.numSlots false))

/-- Slot `d` is in the cone `c`, or is no slot of the design (a step reads it as `badVal`). -/
@[inline] def inCone (D : DesignCert) (c : Array Bool) (d : Nat) : Bool :=
  c.getD d false || !(d < D.numSlots)

/-- `c` holds every output's slot and every slot a node in it reads (`inCone`). -/
def coneClosed (D : DesignCert) (c : Array Bool) : Bool :=
  D.outputs.all (fun o => inCone D c o.slot) &&
    (List.range D.nodes.size).all (fun j =>
      !c.getD (D.sources.size + j) false || (D.nodes[j]?.getD default).deps.all (inCone D c))

/-- What evaluating the outputs alone needs, computed once per design: whether the cone checks,
the source slots in it, and the node slots in it in order. -/
structure ConePlan where
  ok    : Bool
  srcs  : List Nat
  nodes : List Nat

def conePlanOf (D : DesignCert) (c : Array Bool) : ConePlan :=
  { ok := coneClosed D c
    srcs := (List.range D.sources.size).filter (c.getD · false)
    nodes := D.topo.filter (c.getD · false) }

/-- The output cone's plan (module header). -/
def conePlan (D : DesignCert) : ConePlan := conePlanOf D (outCone D)

/-- `evalNodeG` of the design's graph, without building the graph. -/
@[inline] def coneNode (D : DesignCert) (a : SlotEnv) (n : Nat) : CertVal :=
  match D.nodeAt? n with
  | none => denoteRef a n
  | some c => eval_op_cert c.op c.width (c.deps.toList.map (denoteRef a))

/-- `interpretDesign`'s outputs, without its next state. -/
def interpOutputs (D : DesignCert) (i : RuntimeInput) (s : RuntimeState) : Array BV :=
  let G := D.toGraphCert
  let rho := evalGraphG G.topo G (srcEnv D i s)
  D.outputs.map fun o => bv_resize o.width (rho o.slot).asBV

theorem interpOutputs_eq (D : DesignCert) (e : ClockEdges) (i : RuntimeInput) (s : RuntimeState) :
    interpOutputs D i s = (interpretDesign D e i s).outputs := rfl

/-- One node of the cone into the slot array: its value is computed before the array is written,
so the array stays unshared and is written in place. -/
@[inline] def coneStep (D : DesignCert) (a : SlotEnv) (n : Nat) : SlotEnv :=
  let v := coneNode D a n
  a.set! n v

/-- One source of the cone into the slot array. -/
@[inline] def coneSrc (D : DesignCert) (i : RuntimeInput) (s : RuntimeState) (a : SlotEnv) (k : Nat) :
    SlotEnv :=
  a.set! k (srcEnv D i s k)

/-- **The outputs, evaluated on the output cone alone**: the cone's sources, then its nodes in
order, into an array of the design's slots (every other slot `badVal`), as `interpretDesign`
evaluates them; `interpOutputs` when the plan does not check. The cost is the cone's, plus one
array of the design's slots. -/
def coneOutputs (D : DesignCert) (p : ConePlan) (i : RuntimeInput) (s : RuntimeState) : Array BV :=
  if p.ok then
    let a := p.nodes.foldl (coneStep D) (p.srcs.foldl (coneSrc D i s) (Array.replicate D.numSlots badVal))
    D.outputs.map fun o => bv_resize o.width (denoteRef a o.slot).asBV
  else interpOutputs D i s

/-- How many nodes the output cone has (its plan's), for a driver's choice and note. -/
def ConePlan.size (p : ConePlan) : Nat := p.nodes.length

/-- The cone checks and has at most 1/32 of the design's nodes (module header). -/
def ConePlan.cheap (p : ConePlan) (D : DesignCert) : Bool := p.ok && 32 * p.size ≤ D.nodes.size

theorem coneNode_eq (D : DesignCert) (a : SlotEnv) (n : Nat) :
    coneNode D a n = evalNodeG D.toGraphCert (denoteRef a) n := by
  unfold coneNode evalNodeG
  rw [toGraphCert_nodes]
  cases D.nodeAt? n <;> rfl

theorem denoteRef_set (a : SlotEnv) {n : Nat} (hn : n < a.size) (v : CertVal) :
    denoteRef (a.set! n v) = envSetG (denoteRef a) n v := by
  funext m
  unfold denoteRef envSetG
  by_cases hm : m = n
  · subst hm
    simp [Array.set!_eq_setIfInBounds, Array.getElem?_setIfInBounds_self_of_lt hn]
  · simp only [hm, ↓reduceIte, Array.set!_eq_setIfInBounds]
    rw [Array.getElem?_setIfInBounds_ne (Ne.symm hm)]

/-- The array fold of the cone's nodes is the traversal of them. -/
theorem foldl_coneNode (D : DesignCert) :
    ∀ (ns : List Nat) (a : SlotEnv), (∀ n ∈ ns, n < a.size) →
      denoteRef (ns.foldl (coneStep D) a) = evalGraphG ns D.toGraphCert (denoteRef a)
  | [], _, _ => rfl
  | n :: ns, a, h => by
    simp only [List.foldl_cons]
    have hn : n < a.size := h n (List.mem_cons_self ..)
    rw [foldl_coneNode D ns _ (fun m hm => by
      rw [coneStep, Array.size_set!]; exact h m (List.mem_cons_of_mem _ hm))]
    show evalGraphG ns D.toGraphCert (denoteRef (a.set! n (coneNode D a n))) =
      evalGraphG ns D.toGraphCert (envSetG (denoteRef a) n (evalNodeG D.toGraphCert (denoteRef a) n))
    rw [denoteRef_set a hn, coneNode_eq]

/-- Setting slots to a value each depends on alone: the last setting of a slot, or what was
there. -/
theorem denoteRef_foldl_set (g : Nat → CertVal) :
    ∀ (ks : List Nat) (a : SlotEnv) (m : Nat), (∀ k ∈ ks, k < a.size) →
      denoteRef (ks.foldl (fun a k => a.set! k (g k)) a) m = if m ∈ ks then g m else denoteRef a m
  | [], _, m, _ => by simp
  | k :: ks, a, m, h => by
    simp only [List.foldl_cons]
    have hk : k < a.size := h k (List.mem_cons_self ..)
    rw [denoteRef_foldl_set g ks _ m (fun j hj => by
      rw [Array.size_set!]; exact h j (List.mem_cons_of_mem _ hj)), denoteRef_set a hk]
    by_cases hm : m ∈ ks
    · simp [hm]
    · by_cases hmk : m = k
      · subst hmk; simp [hm, envSetG]
      · simp [hm, hmk, envSetG]

/-- A traversal of a list and a traversal of the part of it a filter keeps agree on a set `P` of
slots: every slot of the list in `P` is kept, and each slot of `P` evaluates alike from
environments that agree on `P`. -/
theorem evalGraphG_filter_agreeOn {V : Type} [NodeSemantics V] (G : GraphCert) (P : Nat → Prop)
    (f : Nat → Bool)
    (hn : ∀ n, P n → ∀ e1 e2 : Nat → V, (∀ m, P m → e1 m = e2 m) →
      evalNodeG G e1 n = evalNodeG G e2 n) :
    ∀ (ns : List Nat) (e1 e2 : Nat → V), (∀ n ∈ ns, P n → f n = true) →
      (∀ m, P m → e1 m = e2 m) →
      ∀ m, P m → evalGraphG ns G e1 m = evalGraphG (ns.filter f) G e2 m
  | [], _, _, _, h, m, hm => h m hm
  | n :: ns, e1, e2, hk, h, m, hm => by
    have hk' : ∀ n' ∈ ns, P n' → f n' = true := fun n' h' => hk n' (List.mem_cons_of_mem _ h')
    show evalGraphG ns G (envSetG e1 n (evalNodeG G e1 n)) m = evalGraphG ((n :: ns).filter f) G e2 m
    cases hf : f n
    · -- not kept: `n` is not in `P`
      rw [List.filter_cons_of_neg (by simp [hf])]
      refine evalGraphG_filter_agreeOn G P f hn ns _ _ hk' ?_ m hm
      intro m' hm'
      simp only [envSetG]
      by_cases hmn : m' = n
      · subst hmn
        have := hk m' (List.mem_cons_self ..) hm'
        rw [hf] at this; cases this
      · simp only [hmn, ↓reduceIte]; exact h m' hm'
    · rw [List.filter_cons_of_pos hf]
      show _ = evalGraphG (ns.filter f) G (envSetG e2 n (evalNodeG G e2 n)) m
      refine evalGraphG_filter_agreeOn G P f hn ns _ _ hk' ?_ m hm
      intro m' hm'
      simp only [envSetG]
      by_cases hmn : m' = n
      · subst hmn
        simp only [↓reduceIte]
        exact hn m' hm' e1 e2 h
      · simp only [hmn, ↓reduceIte]; exact h m' hm'

/-- **The cone's outputs are the design's**, at every edge vector, input and state. -/
theorem coneOutputs_eq (D : DesignCert) (e : ClockEdges) (i : RuntimeInput) (s : RuntimeState) :
    coneOutputs D (conePlan D) i s = (interpretDesign D e i s).outputs := by
  unfold coneOutputs conePlan
  generalize outCone D = c
  by_cases hok : (conePlanOf D c).ok = true
  · rw [ite_eq_left hok]
    have hcl : coneClosed D c = true := hok
    unfold coneClosed at hcl
    simp only [Bool.and_eq_true, List.all_eq_true, List.mem_range, Array.all_eq_true_iff_forall_mem] at hcl
    obtain ⟨hout, hnodes⟩ := hcl
    let P : Nat → Prop := fun m => inCone D c m = true
    -- each slot of the cone evaluates alike from environments that agree on the cone
    have hnd : ∀ n, P n → ∀ e1 e2 : Nat → CertVal, (∀ m, P m → e1 m = e2 m) →
        evalNodeG D.toGraphCert e1 n = evalNodeG D.toGraphCert e2 n := by
      intro n hn e1 e2 h
      apply evalNodeG_of_deps n e1 e2 (fun _ => h n hn)
      intro nd hnd d hd
      obtain ⟨hS, hj⟩ := nodeAt?_some hnd
      have hlt : n - D.sources.size < D.nodes.size := (Array.getElem?_eq_some_iff.mp hj).1
      have hn' : D.sources.size + (n - D.sources.size) = n := by omega
      have hcn : c.getD n false = true := by
        simp only [P, inCone, Bool.or_eq_true, Bool.not_eq_eq_eq_not, Bool.not_true,
          decide_eq_false_iff_not] at hn
        rcases hn with hn | hn
        · exact hn
        · simp only [DesignCert.numSlots] at hn; omega
      apply h d
      have := hnodes (n - D.sources.size) hlt
      rw [hn', hcn, hj] at this
      simp only [Bool.not_true, Option.getD_some, Bool.false_or, Array.all_eq_true_iff_forall_mem] at this
      exact this d (Array.mem_toList_iff.mp hd)
    -- the start: the cone's sources, every other slot `badVal`; it agrees with the sources'
    -- environment on the cone
    let a0 := (conePlanOf D c).srcs.foldl (coneSrc D i s) (Array.replicate D.numSlots badVal)
    have hsz : ∀ (ks : List Nat) (a : SlotEnv), (ks.foldl (coneSrc D i s) a).size = a.size := by
      intro ks
      induction ks with
      | nil => intro a; rfl
      | cons k ks ih => intro a; simp only [List.foldl_cons]; rw [ih, coneSrc, Array.size_set!]
    have hsrcs : ∀ k ∈ (conePlanOf D c).srcs, k < (Array.replicate D.numSlots badVal).size := by
      intro k hk
      simp only [conePlanOf, List.mem_filter, List.mem_range] at hk
      simp only [Array.size_replicate, DesignCert.numSlots]; omega
    have hrep : ∀ m, denoteRef (Array.replicate D.numSlots badVal) m = badVal := by
      intro m
      simp only [denoteRef, Array.getElem?_replicate]
      split <;> rfl
    have h0 : ∀ m, P m → denoteRef a0 m = srcEnv D i s m := by
      intro m hm
      show denoteRef ((conePlanOf D c).srcs.foldl (fun a k => a.set! k (srcEnv D i s k))
        (Array.replicate D.numSlots badVal)) m = _
      rw [denoteRef_foldl_set (srcEnv D i s) _ _ m hsrcs]
      by_cases hS : m < D.sources.size
      · have hcm : c.getD m false = true := by
          simp only [P, inCone, Bool.or_eq_true, Bool.not_eq_eq_eq_not, Bool.not_true,
            decide_eq_false_iff_not] at hm
          rcases hm with hm | hm
          · exact hm
          · simp only [DesignCert.numSlots] at hm; omega
        rw [ite_eq_left (by
          simp only [conePlanOf, List.mem_filter, List.mem_range]
          exact ⟨hS, hcm⟩)]
      · rw [ite_eq_right (by simp [conePlanOf]; omega), hrep]
        have hn : D.sources[m]? = none := Array.getElem?_eq_none (by omega)
        unfold srcEnv
        rw [hn]
    -- the traversal of the cone's nodes from the start is the array
    have hlt : ∀ n ∈ (conePlanOf D c).nodes, n < a0.size := by
      intro n hn
      simp only [conePlanOf, List.mem_filter] at hn
      rw [hsz, Array.size_replicate]
      exact (DesignCert.mem_topo_iff.mp hn.1).2
    have hview := foldl_coneNode D (conePlanOf D c).nodes a0 hlt
    -- the whole traversal and the cone's agree on the cone
    have hkept : ∀ n ∈ D.toGraphCert.topo, P n → (c.getD · false) n = true := by
      intro n hn hpn
      have hr := (DesignCert.mem_topo_iff.mp hn).2
      simp only [P, inCone, Bool.or_eq_true, Bool.not_eq_eq_eq_not, Bool.not_true,
        decide_eq_false_iff_not] at hpn
      rcases hpn with hpn | hpn
      · exact hpn
      · exact absurd hr hpn
    show D.outputs.map (fun o => bv_resize o.width
        (denoteRef ((conePlanOf D c).nodes.foldl (coneStep D) a0) o.slot).asBV) = _
    rw [hview]
    simp only [interpretDesign]
    apply Array.map_congr_left
    intro o ho
    have hpo : P o.slot := hout o ho
    rw [evalGraphG_filter_agreeOn D.toGraphCert P (c.getD · false) hnd D.toGraphCert.topo
      (srcEnv D i s) (srcEnv D i s) hkept (fun _ _ => rfl) o.slot hpo]
    rw [evalGraphG_agreeOn D.toGraphCert D.toGraphCert P hnd _ (srcEnv D i s) (denoteRef a0)
      (fun m hm => (h0 m hm).symm) o.slot hpo]
    rfl
  · rw [ite_eq_right hok]
    exact interpOutputs_eq D e i s

end Moore

/-! ## A peek for an engine that has none -/

/-- `E` with `pk` as its peek. -/
def Engine.withPeek {σ : Type} (E : Engine σ)
    (pk : ClockEdges → RuntimeInput → σ → Except (String × σ) (Array BV × σ)) : Engine σ :=
  { E with peek? := some pk }

/-- A peek that hands its state back and gives `ref`'s outputs keeps an engine sound. -/
theorem Engine.SoundWith.withPeek {σ : Type} {E : Engine σ} {ref : RefStep} {Inv : σ → Prop}
    {pk : ClockEdges → RuntimeInput → σ → Except (String × σ) (Array BV × σ)}
    (h : E.SoundWith ref Inv)
    (hpk : ∀ q, Inv q → ∀ e i o q', pk e i q = .ok (o, q') →
      q' = q ∧ o = (ref e i (E.view q)).outputs) :
    (E.withPeek pk).SoundWith ref Inv where
  load := h.load
  reload := h.reload
  step := h.step
  peek pk' hp q hq e i o q' hs := by
    simp only [Engine.withPeek, Option.some.injEq] at hp
    subst hp
    obtain ⟨rfl, ho⟩ := hpk q hq e i o q' hs
    exact ⟨hq, ho, rfl⟩

/-- The Moore peek of an engine on runtime states: its step's runtime check (`chk`: a refusal's
message, or none), then the outputs of the output cone (`Moore.coneOutputs` with the cone's plan
`p`), the state as it was. -/
def moorePeekOf (chk : ClockEdges → RuntimeInput → RuntimeState → Option String) (D : DesignCert)
    (p : Moore.ConePlan) :
    ClockEdges → RuntimeInput → RuntimeState → Except (String × RuntimeState) (Array BV × RuntimeState) :=
  fun e i s =>
    match chk e i s with
    | some err => .error (err, s)
    | none => .ok (Moore.coneOutputs D p i s, s)

theorem moorePeekOf_ok {chk : ClockEdges → RuntimeInput → RuntimeState → Option String}
    {D : DesignCert} {e : ClockEdges} {i : RuntimeInput} {s s' : RuntimeState} {o : Array BV}
    (h : moorePeekOf chk D (Moore.conePlan D) e i s = .ok (o, s')) :
    s' = s ∧ o = (interpretDesign D e i s).outputs := by
  unfold moorePeekOf at h
  split at h
  · cases h
  · simp only [Except.ok.injEq, Prod.mk.injEq] at h
    rw [← Moore.coneOutputs_eq D e i s]
    exact ⟨h.2.symm, h.1.symm⟩

/-- The direct simulator's runtime check, as a refusal's message. -/
def irCheck (D : DesignCert) (e : ClockEdges) (i : RuntimeInput) (s : RuntimeState) : Option String :=
  match Direct.checkRuntime D e i s with
  | .error err => some err.render
  | .ok _ => none

/-- The Moore peek of `ir` (staged or raw): its runtime check, then the output cone's outputs. -/
def irMoorePeek (D : DesignCert) (p : Moore.ConePlan) := moorePeekOf (irCheck D) D p

/-- `ref`'s: the output cone's outputs (`ref` refuses nothing). -/
def refMoorePeek (D : DesignCert) (p : Moore.ConePlan) := moorePeekOf (fun _ _ _ => none) D p

/-- The ir engines and the ref engine with their Moore peeks are sound, as without them. -/
theorem irEngine_moore_sound {D : DesignCert} (hd : Direct.checkDesign D = .ok ()) :
    ((irEngine D).withPeek (irMoorePeek D (Moore.conePlan D))).Sound (interpretDesign D) := by
  obtain ⟨Inv, h⟩ := irEngine_sound hd
  exact ⟨Inv, h.withPeek fun _ _ _ _ _ _ hs => moorePeekOf_ok hs⟩

theorem irRawEngine_moore_sound {D : DesignCert} (hd : Direct.checkDesign D = .ok ()) :
    ((irRawEngine D).withPeek (irMoorePeek D (Moore.conePlan D))).Sound (interpretDesign D) := by
  obtain ⟨Inv, h⟩ := irRawEngine_sound hd
  exact ⟨Inv, h.withPeek fun _ _ _ _ _ _ hs => moorePeekOf_ok hs⟩

theorem refEngine_moore_sound (D : DesignCert) :
    ((refEngine D).withPeek (refMoorePeek D (Moore.conePlan D))).Sound (interpretDesign D) := by
  obtain ⟨Inv, h⟩ := refEngine_sound D
  exact ⟨Inv, h.withPeek fun _ _ _ _ _ _ hs => moorePeekOf_ok hs⟩

end Compiler

#audit_axioms Compiler.Moore.isMoore_sound
#audit_axioms Compiler.Moore.coneOutputs_eq
#audit_axioms Compiler.irEngine_moore_sound
#audit_axioms Compiler.irRawEngine_moore_sound
#audit_axioms Compiler.refEngine_moore_sound
