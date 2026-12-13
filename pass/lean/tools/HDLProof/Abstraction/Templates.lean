/-
`Abstraction.Templates` -- the readable side of the template language's generic family.

`buffersSpec` is the family `buffers` of `scripts/abs_dsl.py` as a `Theory.Spec`: independent
streams, each pushed on one channel and popped on another, at a point of three axes per stream:
- `Order.fifo` (a pop takes the oldest entry) or `Order.bag` (a pop takes the entry its response
  word picks);
- `Data.unchanged` (a pop presents the pushed fields) or `Data.free` (nothing is stored but the
  count; a pop presents nothing and receives its fields as a response);
- `cap` (at most `cap` entries).

The state is, per stream, its entries oldest first (each entry the list of its field values; an
empty list under `Data.free`). The Verilog the same point generates stores the same queues in flat
registers of `cap` entries; the link between the two is not proved (the readable model is for
reading and for the order lemmas below).

The order lemmas say that a coarser point allows at least what a finer one does, on the same state:
- `cap_mono`: raising one stream's capacity keeps every allowed event allowed, with the same next
  state and the same presented words;
- `bag_of_fifo`: a FIFO's pop is a bag's pop with pick 0 (same next state and words).
-/
import HDLProof.Theory.Channels

namespace HDLProof.Abstraction.Templates

inductive Order where
  | fifo
  | bag
deriving DecidableEq, Repr, Inhabited

inductive Data where
  | unchanged
  | free
deriving DecidableEq, Repr, Inhabited

/-- One stream's point: its name, its fields' widths, and its options on the three axes. -/
structure StreamPt where
  name   : String
  fields : List Nat
  order  : Order
  data   : Data
  cap    : Nat
deriving DecidableEq, Repr, Inhabited

/-- A channel: push or pop of stream `i`. -/
inductive Ch where
  | push (i : Nat)
  | pop (i : Nat)
deriving DecidableEq, Repr, Inhabited

/-- The state: per stream, its entries, oldest first. -/
abbrev St := List (List (List Nat))

/-- Remove entry `k` of a list. -/
def dropAt {α : Type} : List α → Nat → List α
  | [], _ => []
  | _ :: xs, 0 => xs
  | x :: xs, k + 1 => x :: dropAt xs k

/-- The entries of stream `i`. -/
def ents (s : St) (i : Nat) : List (List Nat) := s.getD i []

/-- The pick of a pop: 0 for a FIFO, the response's first word for a bag. -/
def pickOf (p : StreamPt) (r : List Nat) : Nat := if p.order = .bag then r.headD 0 else 0

/-- The family `buffers` at a point (one `StreamPt` per stream). -/
def buffersSpec (ss : List StreamPt) : Theory.Spec St Ch (List Nat) (List Nat) where
  en s c := match c with
    | .push i => match ss[i]? with
      | some p => decide ((ents s i).length < p.cap)
      | none => false
    | .pop i => match ss[i]? with
      | some _ => decide (0 < (ents s i).length)
      | none => false
  out s c := match c with
    | .push _ => []
    | .pop i => match ss[i]? with
      | some p => if p.data = .unchanged ∧ p.order = .fifo then (ents s i).headD [] else []
      | none => []
  δ s c r := match c with
    | .push i => match ss[i]? with
      | some p => s.set i (ents s i ++ [if p.data = .unchanged then r else []])
      | none => s
    | .pop i => match ss[i]? with
      | some p => s.set i (dropAt (ents s i) (pickOf p r))
      | none => s

/-- Raising stream `i`'s capacity keeps every allowed event allowed, with the same next state and
the same presented words. -/
theorem cap_mono (ss : List StreamPt) (i : Nat) (p : StreamPt) (hi : ss[i]? = some p)
    (s : St) (c : Ch) (r : List Nat)
    (hen : (buffersSpec ss).en s c = true) :
    let ss' := ss.set i { p with cap := p.cap + 1 }
    (buffersSpec ss').en s c = true ∧ (buffersSpec ss').δ s c r = (buffersSpec ss).δ s c r ∧
      (buffersSpec ss').out s c = (buffersSpec ss).out s c := by
  intro ss'
  have hlt : i < ss.length := (List.getElem?_eq_some_iff.mp hi).1
  have hget : ∀ j, ss'[j]? = if j = i then some { p with cap := p.cap + 1 } else ss[j]? := by
    intro j
    simp only [ss', List.getElem?_set]
    by_cases hj : i = j
    · subst hj; simp [hlt]
    · simp [hj, Ne.symm hj]
  cases c with
  | push j =>
    simp only [buffersSpec] at hen ⊢
    rw [hget j]
    by_cases hj : j = i
    · subst hj; rw [hi] at hen; simp at hen ⊢; refine ⟨by omega, ?_⟩; simp [hi]
    · simp only [hj, ite_false]; exact ⟨hen, trivial, trivial⟩
  | pop j =>
    simp only [buffersSpec] at hen ⊢
    rw [hget j]
    by_cases hj : j = i
    · subst hj; rw [hi] at hen; simp at hen ⊢; refine ⟨hen, ?_, ?_⟩
      · simp [hi, pickOf]
      · simp [hi]
    · simp only [hj, ite_false]; exact ⟨hen, trivial, trivial⟩

/-- A FIFO stream's pop is a bag stream's pop with pick 0: the same next state. -/
theorem bag_of_fifo (ss : List StreamPt) (i : Nat) (p : StreamPt) (hi : ss[i]? = some p)
    (hp : p.order = .fifo) (s : St) (r : List Nat) :
    let ss' := ss.set i { p with order := .bag }
    (buffersSpec ss').en s (.pop i) = (buffersSpec ss).en s (.pop i) ∧
      (buffersSpec ss').δ s (.pop i) [0] = (buffersSpec ss).δ s (.pop i) r := by
  intro ss'
  have h' : ss'[i]? = some { p with order := .bag } := by
    simp only [ss', List.getElem?_set]
    have : i < ss.length := (List.getElem?_eq_some_iff.mp hi).1
    simp [this]
  simp only [buffersSpec, h', hi, pickOf, hp]
  simp

end HDLProof.Abstraction.Templates
