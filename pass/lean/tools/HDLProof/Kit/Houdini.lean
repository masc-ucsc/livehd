/-
`Kit.Houdini` -- the largest inductive subset of a candidate conjunct list (Houdini), for
`sym_verify conj:<spec> houdini`.

Each round runs `Kit.ConjRun.proveConj` on the lines still kept. A line whose conjunct is not
preserved under the kept lines' hypotheses (`notInductive`) is dropped, and so is every line whose
conjunct fails in the start state (a base counterexample: each kept line's base obligation is then
solved alone, `baseFailing`). The loop ends when a round proves every kept conjunct, or when no
line is left. The intersection of all inductive subsets is itself inductive, and a line is dropped
only when no inductive subset of the current lines contains it, so the kept set is the largest
inductive subset of the candidates (Flanagan and Leino, FME 2001).

Untrusted: the verdict is the last round's verified check (`sideOKC && checkT` over that round's
runs, which is `runConjTOf`), done by the caller exactly as for a plain `conj:` run. A dropped line
is not refuted by this loop: it may hold on every reachable state and still not be inductive with
the others. The caller records why each line was dropped (`HoudiniDrop`).
-/
import HDLProof.Kit.ConjRun

open Compiler Projection HDLProof HDLProof.Sym Projection.MemProjection Projection.HwMem
open Std.Tactic.BVDecide

namespace HDLProof.Driver

/-- Why a line was dropped, and in which round. -/
structure HoudiniDrop where
  line   : String
  round  : Nat
  reason : String

/-- The line a conjunct's report tag belongs to: `<line>`, `<line>[<bit>]`, `... | <case>`. -/
def lineOfTag (tag : String) : String :=
  let t := (tag.splitOn " | ").headD tag
  (t.splitOn "[").headD t

/-- The lines left after dropping `gone`, their `hyps:` and `split:` references to dropped lines
removed. -/
def keepLines (lines : List SpecLine) (gone : List String) : List SpecLine :=
  (lines.filter (fun l => !gone.contains l.name)).map fun l =>
    { l with hyps := l.hyps.map (·.filter (fun h => !gone.contains h)),
             split := match l.split with
               | some s => if gone.contains s then none else some s
               | none => none }

/-- The kept lines whose conjunct fails in the start state: each line's base obligation solved
alone over one base run. -/
def baseFailing (J : ConjJob) (names : Array String) (lineNames : List String) : IO (Except String (List String)) := do
  let sp := J.sp
  let rb := baseRunC J.D J.S sp.plain J.s0
  let (sB, stB) ← match rb with
    | .ok ([s], st) => pure (s, st)
    | .ok _ => return .error "base run shape"
    | .error e => return .error s!"base run: {e}"
  let mut bad : List String := []
  for t in List.range sp.conjs.length do
    let ln := lineOfTag (names.getD t s!"conj{t}")
    if bad.contains ln || !lineNames.contains ln then continue
    let sp1 : ConjTSpec := { sp with conjs := [sp.conjs.getD t default], hyps := [none], split := [none] }
    let some φ := baseOblT sp1 J.s0 stB sB | return .error s!"{ln}: the base obligation could not be built"
    let (a, _, _, _) ← solve J.solver J.work s!"{J.filePre}_hbase_{t}" φ (cache := J.cache)
    match a with
    | .sat _ => bad := bad ++ [ln]
    | .unsat _ => pure ()
    | .failed w => return .error s!"{ln}: solver: {w}"
  return .ok bad

end HDLProof.Driver
