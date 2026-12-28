import LeanSemanticPrimitives.Projection.AxiomGate

/-!
# Written early, rolled back

A renamed register file is state that a token writes before it commits: the token writes a
physical cell early, and the cell becomes architectural when the token commits and the committed
map (architectural index → cell) names it. A token that is killed before it commits rolls back: its
write must never be seen through the committed map. `lhd formal verify` checks this with one
arbitrary token, one arbitrary cell and one arbitrary architectural index
(inou/prp/prp2lnast_goals.cpp, a point's `early` and `commit` fields):
- `token.<t>.status`: each token identity is unborn, live, delivered or cancelled (it was killed
  or dropped), and only moves forward: unborn → live → delivered or cancelled;
- `token.<t>.owner`: nothing writes a cell the committed map names, and no other token writes a
  cell whose last writer is a live token;
- `token.<t>.commit`: an entry of the committed map changes only in a cycle where a token commits,
  and then it names a cell that a committing token wrote last;
- `token.<t>.rollback`: a cancelled token's cell is not named by the committed map.

A cycle may hold several early writes (several cells of one token, several write ports, several
arrays: a cell `C` names an array and an entry) and several commits; a committed state of several
maps is one map whose index `B` names the map and the entry.

The proofs hold for every token, cell and index, so they give, for every run:
- `committed_delivered`: every cell the committed map names holds its reset value or the write of
  a delivered token;
- `killed_unreachable`: a cancelled token's write is never named by the committed map (this is
  what `rollback` checks, here derived from the other goals);
- `last_commit_wins`: the cell the map names for an index was last written by the token that
  committed when that entry last changed: the committed view is the delivered tokens' writes,
  applied in commit order;
- `status_final`: a delivered token is never cancelled, and a cancelled one never delivered.

Identities are generation-qualified: the solver numbers tokens with a counter that wraps, and an
identity here is a number together with its generation, so it names one token only.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Rollback

/-- Where a token identity is. -/
inductive St where
  | unborn
  | live
  | delivered
  | cancelled
  deriving DecidableEq

/-- One cycle: the early writes, in port order (a later write of a cell wins; each names its token,
the cell and the value), and the tokens that commit. -/
structure Cycle (Id C V : Type) where
  writes : List (Id × C × V)
  commits : List Id

variable {Id C B V : Type} [DecidableEq C]

/-- The value the writes give cell `c`, the last one winning, if any writes it. -/
def lastV : List (Id × C × V) → C → Option V
  | [], _ => none
  | (_, c', v) :: ws, c => match lastV ws c with
    | some x => some x
    | none => if c' = c then some v else none

/-- The token whose write of cell `c` wins, if any. -/
def lastI : List (Id × C × V) → C → Option Id
  | [], _ => none
  | (w, c', _) :: ws, c => match lastI ws c with
    | some x => some x
    | none => if c' = c then some w else none

/-- A run: the events of each cycle, the early state `mem`, the committed map `map` and the state
of each identity, at the start of each cycle. `mem` changes only by the writes. -/
structure Run (Id C B V : Type) [DecidableEq C] where
  ev : Nat → Cycle Id C V
  mem : Nat → C → V
  map : Nat → B → C
  st : Nat → Id → St
  mem_step : ∀ n c, mem (n + 1) c = (lastV (ev n).writes c).getD (mem n c)

/-- The token that wrote cell `c` last, before cycle `n`. -/
def lastW (r : Run Id C B V) (c : C) : Nat → Option Id
  | 0 => none
  | n + 1 => match lastI (r.ev n).writes c with
    | some w => some w
    | none => lastW r c n

/-- The token whose write the map names for `b` since that entry last changed, before cycle `n`. -/
def lastC (r : Run Id C B V) (b : B) : Nat → Option Id
  | 0 => none
  | n + 1 => if r.map (n + 1) b ≠ r.map n b then lastW r (r.map (n + 1) b) (n + 1) else lastC r b n

/-- `token.<t>.status`: identities move only forward, and a token commits only while live, and is
delivered from then on. -/
def StatusOK (r : Run Id C B V) : Prop :=
  (∀ n d, r.st n d = .delivered → r.st (n + 1) d = .delivered) ∧
  (∀ n d, r.st n d = .cancelled → r.st (n + 1) d = .cancelled) ∧
  (∀ n d, d ∈ (r.ev n).commits → r.st n d = .live ∧ r.st (n + 1) d = .delivered)

/-- `token.<t>.owner`, its first half: nothing writes a cell the committed map names. -/
def OwnerOK (r : Run Id C B V) : Prop :=
  ∀ n w c v b, (w, c, v) ∈ (r.ev n).writes → r.map n b ≠ c

/-- `token.<t>.commit`: an entry of the map changes only in a cycle where tokens commit, and then
it names a cell that one of them wrote last. -/
def CommitOK (r : Run Id C B V) : Prop :=
  ∀ n b, r.map (n + 1) b ≠ r.map n b → ∃ d, d ∈ (r.ev n).commits ∧ lastW r (r.map (n + 1) b) (n + 1) = some d

theorem lastI_none {ws : List (Id × C × V)} {c : C} (h : ∀ w v, (w, c, v) ∉ ws) : lastI ws c = none := by
  induction ws with
  | nil => rfl
  | cons x ws ih =>
    obtain ⟨w, c', v⟩ := x
    simp only [lastI]
    rw [ih (fun w' v' hm => h w' v' (List.mem_cons_of_mem _ hm))]
    by_cases hc : c' = c
    · subst hc; exact absurd (List.mem_cons_self) (h w v)
    · simp [hc]

theorem lastW_keep (r : Run Id C B V) (c : C) (n : Nat) (h : ∀ w v, (w, c, v) ∉ (r.ev n).writes) :
    lastW r c (n + 1) = lastW r c n := by
  simp only [lastW, lastI_none h]

/-- **Committed cells hold delivered writes.** -/
theorem committed_delivered {r : Run Id C B V} (hs : StatusOK r) (ho : OwnerOK r) (hc : CommitOK r) :
    ∀ n b, lastW r (r.map n b) n = none ∨ ∃ d, lastW r (r.map n b) n = some d ∧ r.st n d = .delivered
  | 0, b => .inl rfl
  | n + 1, b => by
    by_cases hch : r.map (n + 1) b ≠ r.map n b
    · obtain ⟨d, hcm, hw⟩ := hc n b hch
      exact .inr ⟨d, hw, (hs.2.2 n d hcm).2⟩
    · have hmap : r.map (n + 1) b = r.map n b := Classical.not_not.mp hch
      rw [hmap, lastW_keep r _ n (fun w v hw => ho n w _ v b hw rfl)]
      rcases committed_delivered hs ho hc n b with h | ⟨d, hd, hst⟩
      · exact .inl h
      · exact .inr ⟨d, hd, hs.1 n d hst⟩

/-- **Rolled back.** A cancelled token's write is never named by the committed map. -/
theorem killed_unreachable {r : Run Id C B V} (hs : StatusOK r) (ho : OwnerOK r) (hc : CommitOK r)
    (n : Nat) (t : Id) (c : C) (hst : r.st n t = .cancelled) (hw : lastW r c n = some t) (b : B) :
    r.map n b ≠ c := by
  intro hm
  rcases committed_delivered hs ho hc n b with h | ⟨d, hd, hdl⟩
  · rw [hm, hw] at h; cases h
  · rw [hm, hw] at hd
    cases hd
    rw [hst] at hdl
    cases hdl

/-- **In commit order.** The cell the map names for `b` was last written by the token that
committed when the entry `b` last changed. -/
theorem last_commit_wins {r : Run Id C B V} (ho : OwnerOK r) :
    ∀ n b d, lastC r b n = some d → lastW r (r.map n b) n = some d
  | 0, _, _, h => by simp [lastC] at h
  | n + 1, b, d, h => by
    by_cases hch : r.map (n + 1) b ≠ r.map n b
    · rw [lastC, ite_eq_left hch] at h
      exact h
    · have hmap : r.map (n + 1) b = r.map n b := Classical.not_not.mp hch
      rw [lastC, ite_eq_right hch] at h
      rw [hmap, lastW_keep r _ n (fun w v hw => ho n w _ v b hw rfl)]
      exact last_commit_wins ho n b d h

/-- The token `last_commit_wins` names committed in that cycle. -/
theorem last_commit_committed {r : Run Id C B V} (hc : CommitOK r) (n : Nat) (b : B) (h : r.map (n + 1) b ≠ r.map n b) :
    ∃ d, d ∈ (r.ev n).commits ∧ lastC r b (n + 1) = some d := by
  obtain ⟨d, hd, hw⟩ := hc n b h
  exact ⟨d, hd, by rw [lastC, ite_eq_left h]; exact hw⟩

/-- A delivered token stays delivered, a cancelled one stays cancelled: no identity is both. -/
theorem status_final {r : Run Id C B V} (hs : StatusOK r) (d : Id) :
    ∀ m k, (r.st m d = .delivered → r.st (m + k) d = .delivered) ∧
      (r.st m d = .cancelled → r.st (m + k) d = .cancelled)
  | _, 0 => ⟨id, id⟩
  | m, k + 1 => by
    obtain ⟨h1, h2⟩ := status_final hs d m k
    exact ⟨fun h => hs.1 _ d (h1 h), fun h => hs.2.1 _ d (h2 h)⟩

#audit_axioms committed_delivered
#audit_axioms killed_unreachable
#audit_axioms last_commit_wins
#audit_axioms last_commit_committed
#audit_axioms status_final

end Pyrope.Rollback
