/-
`Check.MooreOut` -- a per-output Moore check with some inputs held (decision 3 of the AXI plan's X2).

`Compiler.Moore.isMoore` asks that NO output depend on ANY input in the same step, and it taints every
flop with an asynchronous reset (its value reads the reset input in the same step). Every pulp flop
has an asynchronous reset, so no pulp design passes it, although its registered outputs depend on
the inputs only through `rst_ni`. This check asks less:
- only the outputs it names;
- with the inputs it names HELD: two input vectors that agree on the held inputs (typically
  `rst_ni`, which a run holds at 1).

A source is TAINTED when it reads an input that is not held: an `input` not held, and a
`flopQAsync` whose reset input is not held (when it is held, the flop's value in a step is the same
for both input vectors). A node is tainted when it reads a tainted slot. `isMooreOut D held os`
checks that the taint covers every way a free input reaches a slot (`taintCoversH`, verified, so the
proof does not depend on how the taint was computed) and that no named output's slot is tainted.

`isMooreOut_sound`: when the check holds, each named output of `interpretDesign` is the same for any
two input vectors that agree on the held inputs, at every edge vector and state. On a run
(`refOut_moore`): the output at cycle `n` is a function of the state at `n` and the held inputs at
`n`. So a registered output on a wire (a spill register's valid, ready and payload) is a Moore
boundary: the wire theorem's "guarantee at `n` from the assumptions before `n`", and the existence
of a wired run, rest on it.

Mathlib-free.
-/
import LeanSemanticPrimitives.Compiler.Moore
import HDLProof.Check.RefMapRef

namespace HDLProof.Check

open Compiler Compiler.Moore GraphRefine HDLProof.Sym

/-- A source that reads an input which is not held: an input not held, and a flop whose
asynchronous reset input is not held. -/
def readsFree (held : List Nat) : SourceDesc → Bool
  | .input idx _ => !held.contains idx
  | .flopQAsync _ _ ri _ _ => !held.contains ri
  | _ => false

/-- Two input vectors agree on the held inputs. -/
def AgreeHeld (held : List Nat) (i i' : RuntimeInput) : Prop := ∀ k ∈ held, i[k]? = i'[k]?

theorem sourceValue_held {held : List Nat} {sd : SourceDesc} (h : readsFree held sd = false)
    {i i' : RuntimeInput} (ha : AgreeHeld held i i') (s : RuntimeState) :
    sourceValue i s sd = sourceValue i' s sd := by
  cases sd with
  | input idx w =>
    have hk : held.contains idx = true := by simpa [readsFree] using h
    simp only [sourceValue, ha idx (List.contains_iff_mem.mp hk)]
  | flopQAsync idx w ri rv al =>
    have hk : held.contains ri = true := by simpa [readsFree] using h
    simp only [sourceValue, ha ri (List.contains_iff_mem.mp hk)]
  | const => rfl
  | flopQ => rfl
  | memImg => rfl
  | memConst => rfl

/-- The taint of every slot with the held inputs untainted, in one pass over the nodes. -/
def heldTaint (D : DesignCert) (held : List Nat) : Array Bool :=
  D.nodes.foldl (fun t c => t.push (c.deps.any (tainted t))) (D.sources.map (readsFree held))

/-- `t` covers every way a free input reaches a slot in a step. -/
def taintCoversH (D : DesignCert) (held : List Nat) (t : Array Bool) : Bool :=
  (List.range D.sources.size).all (fun k =>
      tainted t k || !readsFree held (D.sources[k]?.getD (.const 0 0))) &&
    (List.range D.nodes.size).all (fun j =>
      tainted t (D.sources.size + j) || (D.nodes[j]?.getD default).deps.all (fun d => !tainted t d))

/-- No named output's slot is tainted (a name past the outputs fails). -/
def outsClean (D : DesignCert) (t : Array Bool) (os : List Nat) : Bool :=
  os.all fun o => match D.outputs[o]? with
    | some od => !tainted t od.slot
    | none => false

/-- **The named outputs are Moore with the held inputs held.** -/
def isMooreOut (D : DesignCert) (held os : List Nat) : Bool :=
  let t := heldTaint D held
  taintCoversH D held t && outsClean D t os

section
variable {D : DesignCert} {held : List Nat} {t : Array Bool}

theorem taintCoversH_src (h : taintCoversH D held t = true) {k : Nat} {sd : SourceDesc}
    (hk : D.sources[k]? = some sd) (hu : tainted t k = false) : readsFree held sd = false := by
  unfold taintCoversH at h
  simp only [Bool.and_eq_true, List.all_eq_true, List.mem_range] at h
  have hlt : k < D.sources.size := (Array.getElem?_eq_some_iff.mp hk).1
  have := h.1 k hlt
  rw [hk, hu] at this
  simpa using this

theorem taintCoversH_node (h : taintCoversH D held t = true) {j : Nat} {c : DenseNodeCert}
    (hj : D.nodes[j]? = some c) (hu : tainted t (D.sources.size + j) = false) :
    ∀ d ∈ c.deps.toList, tainted t d = false := by
  unfold taintCoversH at h
  simp only [Bool.and_eq_true, List.all_eq_true, List.mem_range] at h
  have hlt : j < D.nodes.size := (Array.getElem?_eq_some_iff.mp hj).1
  have := h.2 j hlt
  rw [hj, hu] at this
  simp only [Option.getD_some, Bool.false_or, Array.all_eq_true_iff_forall_mem,
    Bool.not_eq_eq_eq_not, Bool.not_true] at this
  intro d hd
  exact this d (Array.mem_toList_iff.mp hd)

/-- The traversal from two input vectors that agree on the held inputs agrees on every untainted
slot. -/
theorem evalGraphG_held (hc : taintCoversH D held t = true) {i i' : RuntimeInput}
    (ha : AgreeHeld held i i') (s : RuntimeState) :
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
    exact h d (taintCoversH_node hc hj hn' d hd)
  · intro m hm
    unfold srcEnv
    cases hk : D.sources[m]? with
    | none => rfl
    | some sd => exact sourceValue_held (taintCoversH_src hc hk hm) ha s

end

/-- **The check is sound**: each named output is the same for any two input vectors that agree on
the held inputs, at every edge vector and state. -/
theorem isMooreOut_sound {D : DesignCert} {held os : List Nat} (h : isMooreOut D held os = true)
    (e : ClockEdges) {i i' : RuntimeInput} (ha : AgreeHeld held i i') (s : RuntimeState) :
    ∀ o ∈ os, (interpretDesign D e i s).outputs[o]? = (interpretDesign D e i' s).outputs[o]? := by
  unfold isMooreOut at h
  simp only [Bool.and_eq_true] at h
  obtain ⟨hc, ho⟩ := h
  intro o hoi
  unfold outsClean at ho
  have := (List.all_eq_true.mp ho) o hoi
  cases hod : D.outputs[o]? with
  | none => rw [hod] at this; cases this
  | some od =>
    rw [hod] at this
    have hu : tainted (heldTaint D held) od.slot = false := by simpa using this
    have hlt : o < D.outputs.size := (Array.getElem?_eq_some_iff.mp hod).1
    simp only [interpretDesign, Array.getElem?_map, hod, Option.map_some]
    rw [evalGraphG_held hc ha s od.slot hu]

/-! ## On runs -/

/-- The Moore check passed, as an F1 verdict states it (`sym_refmap moore ... emit:f1:`). -/
def MooreOutChecked (D : DesignCert) (held os : List Nat) : Prop := isMooreOut D held os = true

/-- **On a run, a Moore output is a function of the state and the held inputs**: two runs of `D`
whose states at cycle `n` are equal and whose inputs at `n` agree on the held inputs show the same
named outputs at `n`. -/
theorem refOut_moore {D : DesignCert} {held os : List Nat} (h : MooreOutChecked D held os)
    {r0 r0' : RuntimeState} {ins ins' : Nat → RuntimeInput} {n : Nat}
    (hs : refState D r0 ins n = refState D r0' ins' n) (ha : AgreeHeld held (ins n) (ins' n)) :
    ∀ o ∈ os, (refOut D r0 ins n)[o]? = (refOut D r0' ins' n)[o]? := by
  intro o ho
  simp only [refOut, hs]
  exact isMooreOut_sound h _ ha _ o ho

end HDLProof.Check
