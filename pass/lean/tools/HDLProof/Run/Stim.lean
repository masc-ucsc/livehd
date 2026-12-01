/-
# Stimulus and edge files, as ticks

The `stim v1` and `edges v1` formats, as a library, so a driver can turn a file into the `Tick`
list `Compiler.Direct.refTrace` takes. These are the one reader of each and the one set of
per-cycle rules for every trace driver: `cert_trace`, `cert_run`, the per-design TV and legacy
`--trace` drivers (`Run/Trace`), and `dcert2_memroute` (its stimulus and its `edges:file:`). The
formats and rules:

* `stim v1`: `in <ordinal> <width> <value>` (every cycle) and `at <cycle> in <ordinal> <width>
  <value>` (that cycle wins); an unlisted input is 0 at its declared width.
* `edges v1`: `at <cycle> <b0> <b1> ...`, one bit per clock ordinal; a cycle not listed fires
  every clock. Without a file, `all` fires every clock on every cycle and `third` makes every
  clock quiet on cycles `k % 3 = 2`.

Cycle numbers are absolute: the tick of cycle `k` is the same whether a run starts at 0 or
resumes at a checkpoint before `k`.

`inputAt` and `edgesAt` are the rules; a loop reads them through tables built once per run, so a
cycle does not scan the stimulus or the schedule: `StimTab` (`tests/stim_tab_check.lean` checks
it against `inputAt`) and `EdgeTab` (`EdgeTab.at_of`: its lookup is `edgesAt` on every cycle).
-/
import LeanSemanticPrimitives.Compiler.DirectTrace
import LeanSemanticPrimitives.Projection.AxiomGate
import Std.Data.HashMap

namespace HDLProof
namespace Run

open Compiler Compiler.Direct

structure Stim where
  every : List (Nat × Nat × Int) := []
  at_   : List (Nat × Nat × Nat × Int) := []
deriving Inhabited

def parseStim (txt : String) : Except String Stim := do
  let body := ((txt.splitOn "\n").map (fun l => (l.splitOn "\r").headD "")).filter
                (fun l => l != "" && !l.startsWith "#")
  match body with
  | [] => .error "empty stimulus file"
  | hdr :: rest =>
    if hdr != "stim v1" then .error s!"line 1: expected \"stim v1\", got {repr hdr}"
    -- in file order, pushed to arrays (appending to a list copied it: quadratic)
    let mut ats : Array (Nat × Nat × Nat × Int) := #[]
    let mut evs : Array (Nat × Nat × Int) := #[]
    for l in rest do
      match (l.splitOn " ").filter (· != "") with
      | ["at", c, "in", i, w, v] =>
          match c.toNat?, i.toNat?, w.toNat?, v.toInt? with
          | some c, some i, some w, some v => ats := ats.push (c, i, w, v)
          | _, _, _, _ => throw s!"unparseable {repr l}"
      | ["in", i, w, v] =>
          match i.toNat?, w.toNat?, v.toInt? with
          | some i, some w, some v => evs := evs.push (i, w, v)
          | _, _, _ => throw s!"unparseable {repr l}"
      | _ => throw s!"unrecognised {repr l}"
    pure { every := evs.toList, at_ := ats.toList }

/-- The declared width of input ordinal `i` (from its `SourceDesc.input`), or 1. -/
def inputWidth (D : DesignCert) (i : Nat) : Nat :=
  (D.sources.toList.findSome? fun
    | .input idx w => if idx == i then some w else none
    | _ => none).getD 1

def maxInput (D : DesignCert) : Nat :=
  D.sources.foldl (fun m s => match s with
    | .input idx _ => max m (idx + 1)
    | .flopQAsync _ _ ri _ _ => max m (ri + 1)
    | _ => m) 0

def inputAt (D : DesignCert) (st : Stim) (k : Nat) : RuntimeInput :=
  (List.range (maxInput D)).toArray.map fun i =>
    match st.at_.find? (fun t => t.1 == k && t.2.1 == i) with
    | some (_, _, w, v) => mk_bv w v
    | none =>
      match st.every.find? (fun t => t.1 == i) with
      | some (_, w, v) => mk_bv w v
      | none           => mk_bv (inputWidth D i) 0

/-- The stimulus as tables, built once per run: each input's value on a cycle no `at` line
names it (its first `in` line, else 0 at its declared width), and the `at` lines grouped by
cycle, in file order. `StimTab.inputAt` gives `inputAt`'s inputs (the same first-match rules)
without scanning the stimulus and the design's sources on every cycle
(`tests/stim_tab_check.lean` checks the two against each other). -/
structure StimTab where
  base : RuntimeInput
  at_  : Std.HashMap Nat (Array (Nat × Nat × Int))

def StimTab.of (D : DesignCert) (st : Stim) : StimTab := Id.run do
  let n := maxInput D
  -- each ordinal's width: its first `SourceDesc.input` (else 1)
  let mut width : Array (Option Nat) := Array.replicate n none
  for s in D.sources do
    match s with
    | .input idx w => if idx < n && width[idx]!.isNone then width := width.set! idx (some w)
    | _ => pure ()
  -- each ordinal's value when no `at` line names it: its first `in` line
  let mut every : Array (Option (Nat × Int)) := Array.replicate n none
  for (i, w, v) in st.every do
    if i < n && every[i]!.isNone then every := every.set! i (some (w, v))
  let base := (Array.range n).map fun i =>
    match every[i]! with
    | some (w, v) => mk_bv w v
    | none => mk_bv (width[i]!.getD 1) 0
  let mut at_ : Std.HashMap Nat (Array (Nat × Nat × Int)) := {}
  for (c, i, w, v) in st.at_ do
    at_ := at_.insert c ((at_.getD c #[]).push (i, w, v))
  return { base, at_ }

/-- Cycle `k`'s inputs: an input's first `at` line for cycle `k` wins, else its base value. -/
def StimTab.inputAt (t : StimTab) (k : Nat) : RuntimeInput :=
  match t.at_.get? k with
  | none => t.base
  | some ls => ls.foldr (fun (i, w, v) acc => if i < acc.size then acc.set! i (mk_bv w v) else acc) t.base

/-- An `edges v1` schedule: `at <cycle> <b0> <b1> ...`, one bit per clock ordinal. -/
def parseEdges (txt : String) : Except String (List (Nat × Array Bool)) := do
  let body := ((txt.splitOn "\n").map (fun l => (l.splitOn "\r").headD "")).filter
                (fun l => l != "" && !l.startsWith "#")
  match body with
  | [] => .error "empty edges file"
  | hdr :: rest =>
    if hdr != "edges v1" then .error s!"line 1: expected \"edges v1\", got {repr hdr}"
    rest.mapM fun l =>
      match (l.splitOn " ").filter (· != "") with
      | "at" :: c :: bits =>
          match c.toNat?, bits.mapM (fun b => match b with | "0" => some false | "1" => some true | _ => none) with
          | some c, some bs => pure (c, bs.toArray)
          | _, _ => throw s!"unparseable {repr l}"
      | _ => throw s!"unrecognised {repr l}"

/-- Which clocks fire on a cycle: a schedule file, else `third` or every clock. -/
inductive EdgeSpec where
  | all
  | third
  | file (rows : List (Nat × Array Bool))
deriving Inhabited

def edgesAt (D : DesignCert) (e : EdgeSpec) (k : Nat) : ClockEdges :=
  match e with
  | .file rows =>
    match rows.find? (fun r => r.1 == k) with
    | some (_, bs) => (Array.range D.clocks.size).map (fun c => bs.getD c true)
    | none => Array.replicate D.clocks.size true
  | .third =>
    if k % 3 == 2 then Array.replicate D.clocks.size false
    else Array.replicate D.clocks.size true
  | .all => Array.replicate D.clocks.size true

/-! ## The schedule as a table

`edgesAt` on a file scans its rows on every cycle (`find?`), so a run of `n` cycles costs
`n × rows`. `EdgeTab.of D e lim` builds the schedule once: a file's rows as an array indexed by
cycle, for the cycles below `lim` (the run's end) and the largest cycle a row names; `EdgeTab.at`
reads it. `EdgeTab.at_of`: on every cycle it is `edgesAt D e k`, so a loop that reads the table
steps on the ticks of `edgesAt`. -/

/-- The clocks a row of an `edges v1` file fires on its cycle (`edgesAt`'s value there): the
row's bit for each of the design's clocks, and every clock the row has no bit for. -/
def rowEdges (D : DesignCert) (bs : Array Bool) : ClockEdges :=
  (Array.range D.clocks.size).map (fun c => bs.getD c true)

/-- One more than the largest cycle a row names (0 without rows). -/
def rowsTop (rows : List (Nat × Array Bool)) : Nat :=
  rows.foldr (fun r m => max (r.1 + 1) m) 0

/-- Cycles `0 .. n - 1` of a file's schedule: on each the first row naming it, else every clock.
The rows are written last to first, so the first row naming a cycle is written last (the row
`find?` takes); a row at or past `n` writes nothing (`setIfInBounds`: `set!` would report each
such row as an out-of-bounds index on stderr). -/
def fileTab (D : DesignCert) (rows : List (Nat × Array Bool)) (n : Nat) : Array ClockEdges :=
  rows.foldr (fun r t => t.setIfInBounds r.1 (rowEdges D r.2))
    (Array.replicate n (Array.replicate D.clocks.size true))

/-- An edge schedule as a table, built once per run (`EdgeTab.of`; `EdgeTab.at` reads it). -/
structure EdgeTab where
  /-- every clock fires -/
  fire  : ClockEdges
  /-- `third`: no clock fires on cycles `k % 3 = 2` -/
  quiet : Option ClockEdges := none
  /-- a file's schedule on cycles `0 .. rows.size - 1` (`fileTab`) -/
  rows  : Array ClockEdges := #[]
  /-- every row of a file names a cycle below `top` (`rowsTop`) -/
  top   : Nat := 0
  /-- the schedule itself, for a cycle past `rows` that a row may name (one past the run's end) -/
  past  : Nat → ClockEdges

/-- `e` as a table for a run that ends before cycle `lim`: a file's rows by cycle, below `lim`. -/
def EdgeTab.of (D : DesignCert) (e : EdgeSpec) (lim : Nat) : EdgeTab :=
  let fire := Array.replicate D.clocks.size true
  match e with
  | .all => { fire, past := edgesAt D e }
  | .third => { fire, quiet := some (Array.replicate D.clocks.size false), past := edgesAt D e }
  | .file rows =>
    let top := rowsTop rows
    { fire, top, rows := fileTab D rows (min lim top), past := edgesAt D e }

/-- The clocks that fire on cycle `k`: `edgesAt`'s (`EdgeTab.at_of`). -/
@[inline] def EdgeTab.at (t : EdgeTab) (k : Nat) : ClockEdges :=
  if h : k < t.rows.size then t.rows[k]
  else if t.top ≤ k then
    match t.quiet with
    | some q => if k % 3 == 2 then q else t.fire
    | none => t.fire
  else t.past k

theorem edgesAt_file_cons (D : DesignCert) (r : Nat × Array Bool) (rs : List (Nat × Array Bool))
    (k : Nat) :
    edgesAt D (.file (r :: rs)) k = if r.1 = k then rowEdges D r.2 else edgesAt D (.file rs) k := by
  obtain ⟨c, bs⟩ := r
  by_cases h : c = k
  · subst h; simp [edgesAt, rowEdges]
  · simp [edgesAt, h]

theorem fileTab_size (D : DesignCert) (rows : List (Nat × Array Bool)) (n : Nat) :
    (fileTab D rows n).size = n := by
  induction rows with
  | nil => simp [fileTab]
  | cons r rs ih =>
    simp only [fileTab, List.foldr_cons, Array.size_setIfInBounds] at ih ⊢
    exact ih

/-- Below `n`, the table holds `edgesAt`'s value of every cycle. -/
theorem fileTab_getElem? (D : DesignCert) (rows : List (Nat × Array Bool)) {n k : Nat}
    (hk : k < n) : (fileTab D rows n)[k]? = some (edgesAt D (.file rows) k) := by
  induction rows with
  | nil => simp [fileTab, edgesAt, hk]
  | cons r rs ih =>
    have hs := fileTab_size D rs n
    simp only [fileTab, List.foldr_cons] at ih hs ⊢
    rw [Array.getElem?_setIfInBounds, edgesAt_file_cons]
    by_cases h : r.1 = k
    · subst h; simp [hs, hk]
    · simp [h, ih]

theorem lt_rowsTop (rows : List (Nat × Array Bool)) : ∀ r ∈ rows, r.1 < rowsTop rows := by
  induction rows with
  | nil => simp
  | cons r rs ih =>
    intro x hx
    simp only [rowsTop, List.foldr_cons] at ih ⊢
    rcases List.mem_cons.mp hx with rfl | hx
    · omega
    · have := ih x hx; omega

/-- A cycle no row can name fires every clock. -/
theorem edgesAt_file_past (D : DesignCert) (rows : List (Nat × Array Bool)) {k : Nat}
    (hk : rowsTop rows ≤ k) : edgesAt D (.file rows) k = Array.replicate D.clocks.size true := by
  have : rows.find? (fun r => r.1 == k) = none := by
    rw [List.find?_eq_none]
    intro x hx h
    have := lt_rowsTop rows x hx
    simp at h; omega
  simp [edgesAt, this]

/-- **The table is the schedule**: for every schedule, run end and cycle, `EdgeTab.at` is
`edgesAt`. -/
theorem EdgeTab.at_of (D : DesignCert) (e : EdgeSpec) (lim k : Nat) :
    (EdgeTab.of D e lim).at k = edgesAt D e k := by
  cases e with
  | all => simp [EdgeTab.of, EdgeTab.at, edgesAt]
  | third => simp only [EdgeTab.of, EdgeTab.at, edgesAt]; simp
  | file rows =>
    have hrows : (EdgeTab.of D (.file rows) lim).rows = fileTab D rows (min lim (rowsTop rows)) :=
      rfl
    have htop : (EdgeTab.of D (.file rows) lim).top = rowsTop rows := rfl
    unfold EdgeTab.at
    split
    · rename_i h
      have h' : k < min lim (rowsTop rows) := by rwa [hrows, fileTab_size] at h
      have := fileTab_getElem? D rows h'
      rw [← hrows, Array.getElem?_eq_getElem h] at this
      exact Option.some.inj this
    · split
      · rename_i h2
        rw [htop] at h2
        exact (edgesAt_file_past D rows h2).symm
      · rfl

#audit_axioms HDLProof.Run.EdgeTab.at_of

/-- The ticks of cycles `start .. start + n - 1`. -/
def ticks (D : DesignCert) (st : Stim) (e : EdgeSpec) (start n : Nat) : List Tick :=
  (List.range' start n).map fun k => { edges := edgesAt D e k, input := inputAt D st k }

/-- `edges:all`, `edges:third` or `edges:file:<path>`, read. -/
def readEdgeSpec (opt : String) : IO (Except String EdgeSpec) := do
  if opt == "edges:all" then return .ok .all
  if opt == "edges:third" then return .ok .third
  if opt.startsWith "edges:file:" then
    let path := opt.replace "edges:file:" ""
    match parseEdges (← IO.FS.readFile path) with
    | .ok rows => return .ok (.file rows)
    | .error e => return .error s!"{path}: {e}"
  return .error s!"unknown edge option {repr opt}"

end Run
end HDLProof
