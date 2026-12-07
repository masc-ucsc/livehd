/-
  # The axiom gate

  `#audit_axioms X` prints the axioms `X` rests on, in `#print axioms`' message
  format, and then FAILS the build if `X` rests on any axiom outside the
  standard three:

      propext, Classical.choice, Quot.sound

  `#print axioms` alone only reports. A `sorry` anywhere in a dependency shows
  up as `sorryAx`, and a `native_decide` as an axiom whose name has a `_native`
  component (one per call; Lean 4.36 removed the older `Lean.ofReduceBool`).
  Either would be printed and the build would still succeed, so a
  printed audit is only as good as whoever reads it. This command turns the
  same output into a gate.

  `#audit_axioms_native X` additionally admits those native-evaluation axioms
  (`_native.*`, `Lean.ofReduceBool`, `Lean.trustCompiler`). It exists for the
  NAMED trusted-native list only -- theorems whose statement is about one
  concrete design and whose evidence is a compiled run -- and must never be
  used for a theorem stated over all designs.

  ## Why the gate walks the environment itself

  The gate does not call Lean's `collectAxioms` (what `#print axioms` uses). In
  Lean 4.36, `collectAxioms` does not walk an imported declaration: it reads the
  axiom set the declaration's module stored in its `.olean` when it was written
  (`exportedAxiomsExt`, Lean/Util/CollectAxioms.lean). Those stored sets can be
  incomplete. The exporter computes them with one cache shared by the whole
  module, and marks a constant as "no axioms" while its own walk is still
  running (to stop the inductive <-> constructor cycle). When it reaches a
  structure's constructor before the structure, the structure is computed while
  the constructor's entry is that empty mark, so the structure's stored set
  misses every axiom reachable only through the constructor's fields, and every
  importer then believes it. Which of the two is reached first depends on the
  constants' names (the export iterates a hash map), so a rename alone can
  change a printed line. The same gap could hide `sorryAx` or a user axiom.

  So the gate computes the axioms of `X` by its own walk over the kernel
  environment: every constant reachable from `X` through types, values
  (definitions, theorems, opaques), an inductive's constructors, a
  constructor's inductive, a recursor's rules, with one visited set for the
  whole walk and no per-constant result cache, so no constant is ever summed up
  before its walk is complete. Outside the module system (no `module` header,
  as every LiveHD file) every import is loaded with its private part, so the
  kernel environment holds every imported body. The gate refuses, with an
  error, a constant it cannot walk: in a `module` file (whose imports export
  theorems and unexposed definitions as axioms) and when a constant it reaches
  is not in the environment. The printed line keeps `#print axioms`' wording
  and order (`Name.lt`), so logs and the controls read as before.

  The repository's other axiom checks (`auditOrThrow`, `audit_axioms` and
  `d3_proof_gate` in `Compiler/ReifyProof.lean`) use the same walk, through
  `walkAxioms`: it returns the axioms and leaves what to admit to its caller.

  The negative controls (a `sorry`, a `native_decide`, an explicit axiom, and a
  user axiom that `#print axioms` misses behind an imported structure) live in
  `pass/lean/specialization/tests/axiom_gate_controls.lean`, outside the
  library, so the library itself declares no axiom and uses no `sorry`.
-/

import Lean.Elab.Command
import Lean.Util.FoldConsts

namespace Projection.AxiomGate

open Lean Elab Command

/-- The only axioms a theorem stated over all designs may rest on. -/
def stdAxioms : Array Name := #[``propext, ``Classical.choice, ``Quot.sound]

/-- Axioms that record a compiled evaluation rather than a kernel check. -/
--
-- The first two are NAME LITERALS, not `` quotations: Lean 4.36 no longer
-- declares `Lean.ofReduceBool` or `Lean.trustCompiler`, so resolving them is an
-- "unknown constant" error. They are still matched by name, because what this
-- predicate classifies is an axiom recorded in a theorem -- including one read
-- from an olean or a log written by an older toolchain -- rather than a
-- constant that must exist here. `native_decide` on 4.36 produces the third
-- form, `_native.<tac>.ax_N`.
def isNativeAxiom (n : Name) : Bool :=
  n == `Lean.ofReduceBool || n == `Lean.trustCompiler ||
    n.components.any (· == `_native)

/-- The constants one declaration refers to: those in its type, in its value (definitions,
theorems, opaques) and in a recursor's rules, an inductive's constructors and mutual family, a
constructor's inductive and a recursor's family. -/
def declRefs (info : ConstantInfo) : Array Name :=
  let ty := info.type.getUsedConstants
  match info with
  | .defnInfo v   => ty ++ v.value.getUsedConstants
  | .thmInfo v    => ty ++ v.value.getUsedConstants
  | .opaqueInfo v => ty ++ v.value.getUsedConstants
  | .inductInfo v => ty ++ v.ctors.toArray ++ v.all.toArray
  | .ctorInfo v   => ty.push v.induct
  | .recInfo v    => v.rules.foldl (init := ty ++ v.all.toArray) (· ++ ·.rhs.getUsedConstants)
  | .axiomInfo _ | .quotInfo _ => ty

/-- Every axiom reachable from `c` in `env`, sorted by `Name.lt`: one walk with one visited set,
no cached result. `.error n` names a constant the walk reached that `env` does not hold. -/
def reachableAxioms (env : Kernel.Environment) (c : Name) : Except Name (Array Name) := Id.run do
  let mut visited : NameHashSet := ({} : NameHashSet).insert c
  let mut todo : Array Name := #[c]
  let mut axs : Array Name := #[]
  repeat
    let some n := todo.back? | break
    todo := todo.pop
    let some info := env.find? n | return .error n
    if info matches .axiomInfo _ then axs := axs.push n
    for d in declRefs info do
      unless visited.contains d do
        visited := visited.insert d
        todo := todo.push d
  return .ok (axs.qsort Name.lt)

/-- The axioms `c` rests on by the gate's walk (`reachableAxioms`), sorted by `Name.lt` as
`collectAxioms` returns them, for the checks that decide themselves what to admit
(`Compiler/ReifyProof.lean`'s `auditOrThrow`, `audit_axioms`, `d3_proof_gate`). It reads the
kernel's environment as `collectAxioms` does (`checked.get`, which waits until the kernel has
checked every declaration of this file, also one elaborated in parallel), so a caller may rely
on it to force that check. It throws where the gate refuses: in a `module` file, and when the walk
reaches a constant that is not in the environment. -/
def walkAxioms {m : Type → Type} [Monad m] [MonadEnv m] [MonadError m] (c : Name) :
    m (Array Name) := do
  let env ← getEnv
  if env.header.isModule then
    throwError "axiom gate: cannot audit '{c}' in a `module` file: its imports export \
      theorems and unexposed definitions as axioms, so their bodies cannot be walked"
  match reachableAxioms (env.setExporting false).checked.get c with
  | .ok axs => return axs
  | .error n =>
    throwError "axiom gate: cannot audit '{c}': it reaches '{n}', which is not in the \
      environment, so its declaration cannot be walked"

/-- Print as `#print axioms` does, then refuse anything not admitted. -/
def gate (id : Syntax) (native : Bool) : CommandElabM Unit := do
  let cs ← liftCoreM <| realizeGlobalConstWithInfos id
  let env ← getEnv
  if env.header.isModule then
    logError m!"axiom gate: cannot audit {cs} in a `module` file: its imports export \
      theorems and unexposed definitions as axioms, so their bodies cannot be walked"
    return
  -- The kernel's environment, as `collectAxioms` reads it: every declaration of this file is
  -- checked by then (also one elaborated in parallel).
  let kenv := (env.setExporting false).checked.get
  for c in cs do
    match reachableAxioms kenv c with
    | .error n =>
      logError m!"axiom gate: cannot audit '{c}': it reaches '{n}', which is not in the \
        environment, so its declaration cannot be walked"
    | .ok axs =>
      if axs.isEmpty then
        logInfo m!"'{c}' does not depend on any axioms"
      else
        logInfo m!"'{c}' depends on axioms: {axs.map MessageData.ofConstName |>.toList}"
      let bad := axs.filter fun a => !(stdAxioms.contains a || (native && isNativeAxiom a))
      unless bad.isEmpty do
        logError m!"axiom gate: '{c}' depends on non-admitted axioms {bad.toList}"

/-- Print the axioms of a theorem and fail unless they are the standard three. -/
syntax (name := auditAxioms) "#audit_axioms " ident : command

/-- As `#audit_axioms`, also admitting native-evaluation axioms. Trusted-native
list only. -/
syntax (name := auditAxiomsNative) "#audit_axioms_native " ident : command

elab_rules : command
  | `(#audit_axioms $id:ident) => withRef id <| gate id false
  | `(#audit_axioms_native $id:ident) => withRef id <| gate id true

end Projection.AxiomGate
