/-!
# Data independence: a memory is the conjunction of its words (theory extension 3)

A memory linearizable per operation, with each operation's linearization point fixed, is local
(Herlihy and Wing's locality, with the points fixed): a sequence of operations is a run of the whole
memory exactly when, for every address, its projection on that address is a run of one word.
`memOK m ops`: every read returns the current word of the memory `m`. `wordOK a w ops`: the word
at `a` starts at `w`, every read of `a` returns it, every write to `a` updates it, and every other
operation is free (a read of another address returns anything). `memOK_iff_forall_wordOK`: the
whole memory is the conjunction over addresses of the single words.

The words are of any type and a write is any update function: a write per byte lane (a strobe
merge) is one. The AXI instance: a watched-address stub holds the single word `wordOK` describes,
and the memory with every word is the conjunction over every watched address
(axi_proofs `AxiProofs.DataIndep`).

Pure Lean (no Mathlib, no hardware).
-/

namespace HDLProof.Theory

/-- A memory operation at its linearization point: a write applies an update to the word at an
address, a read returns a value for an address; `other` has no effect on the memory. -/
inductive MemOp (A W : Type) where
  | wr (a : A) (f : W → W)
  | rd (a : A) (v : W)
  | other

variable {A W : Type} [DecidableEq A]

/-- The memory `m` with the word at `a` updated by `f`. -/
def memUpd (m : A → W) (a : A) (f : W → W) : A → W := fun x => if x = a then f (m a) else m x

/-- **The whole memory**: every read returns the current word. -/
def memOK : (A → W) → List (MemOp A W) → Prop
  | _, [] => True
  | m, .wr a f :: t => memOK (memUpd m a f) t
  | m, .rd a v :: t => v = m a ∧ memOK m t
  | m, .other :: t => memOK m t

/-- **One word**, at address `a`, starting at `w`: reads of `a` return it, writes to `a` update it,
every other operation is free. -/
def wordOK (a : A) : W → List (MemOp A W) → Prop
  | _, [] => True
  | w, .wr b f :: t => if b = a then wordOK a (f w) t else wordOK a w t
  | w, .rd b v :: t => (b = a → v = w) ∧ wordOK a w t
  | w, .other :: t => wordOK a w t

/-- **Locality (the per-address projection).** A sequence of operations is a run of the memory `m`
exactly when, for every address `a`, it is a run of the word at `a` starting at `m a`. -/
theorem memOK_iff_forall_wordOK : ∀ (ops : List (MemOp A W)) (m : A → W),
    memOK m ops ↔ ∀ a, wordOK a (m a) ops
  | [], m => by simp [memOK, wordOK]
  | .wr b f :: t, m => by
    rw [memOK, memOK_iff_forall_wordOK t]
    constructor
    · intro h a
      have ha := h a
      simp only [memUpd] at ha
      simp only [wordOK]
      by_cases hb : b = a
      · subst hb; simpa using ha
      · rw [if_neg hb]; rwa [if_neg (Ne.symm hb)] at ha
    · intro h a
      have ha := h a
      simp only [wordOK] at ha
      simp only [memUpd]
      by_cases hb : b = a
      · subst hb; simpa using ha
      · rw [if_neg hb] at ha; rwa [if_neg (Ne.symm hb)]
  | .rd b v :: t, m => by
    rw [memOK, memOK_iff_forall_wordOK t]
    simp only [wordOK]
    constructor
    · rintro ⟨hv, h⟩ a
      exact ⟨fun hb => hb ▸ hv, h a⟩
    · intro h
      exact ⟨(h b).1 rfl, fun a => (h a).2⟩
  | .other :: t, m => by
    rw [memOK, memOK_iff_forall_wordOK t]
    simp only [wordOK]

/-- The word at `a` after a run of the whole memory is the word a run of `wordOK a` keeps: the
memory after the operations, read at `a`. -/
def memAfter : (A → W) → List (MemOp A W) → A → W
  | m, [] => m
  | m, .wr a f :: t => memAfter (memUpd m a f) t
  | m, _ :: t => memAfter m t

/-- The single word at `a` after the operations. -/
def wordAfter (a : A) : W → List (MemOp A W) → W
  | w, [] => w
  | w, .wr b f :: t => if b = a then wordAfter a (f w) t else wordAfter a w t
  | w, _ :: t => wordAfter a w t

/-- **The projection of the state**: after any operations, the whole memory's word at `a` is the
single word's, from the same start. -/
theorem memAfter_proj : ∀ (ops : List (MemOp A W)) (m : A → W) (a : A),
    memAfter m ops a = wordAfter a (m a) ops
  | [], _, _ => rfl
  | .wr b f :: t, m, a => by
    simp only [memAfter, wordAfter, memAfter_proj t]
    by_cases hb : b = a
    · subst hb; simp [memUpd]
    · rw [if_neg hb]; simp [memUpd, Ne.symm hb]
  | .rd _ _ :: t, m, a => by simp only [memAfter, wordAfter, memAfter_proj t]
  | .other :: t, m, a => by simp only [memAfter, wordAfter, memAfter_proj t]

end HDLProof.Theory
