/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the terms and the dispatch of a generated module of `ISem` terms (milestone G5a)

A module of `ISem` terms written as Lean source by a program (RISC-V: `LIFTRV32Sail/ISemTerms.lean`, the terms the
reading of `ISemRead.lean` reads off Sail's own `execute`, written by `pass/ISA/Generator/gen_isem_terms.py`) uses
these commands; the model defined by the terms uses the last two:
- `isem_term NAME : T := v`: a term, declared as the reifier declares the terms it reads (`isem_reify`:
  reducibility hints `abbrev`, compiled);
- `isem_dispatch`: the dispatch `semOf` from the model's instruction type, its rows (`Row`) and each row's `disp`
  theorem (`semOf instr = some ⟨_, sem_NAME, env⟩`, by `rfl`);
- `isem_row_eqs d sound`: each row's equation `sem_NAME.eq : ∀ fields s, f s instr = run sem_NAME env s` from a
  theorem `sound` about the dispatch (for a model defined by its terms, `sound` holds by definition);
- `isem_prove_terms cfg`: G1's proof procedure (`proveLoop`) on a goal `model s instr = run t env s`, unfolding the
  terms of the goal (a cross-check of a term against a hand-written model).

Kept apart from the reading (`ISemRead.lean`) so that the reference model's build, which imports the generated
module, does not depend on the reading.
-/
import Lean
import LIFT.ISemBridge

open Lean Meta Elab Command Term

namespace LIFT.ISem

/-- One row of a dispatch (`isem_dispatch`): an instruction kind's name, its term, how its fields make the
model's instruction, and the proof that the dispatch `d` gives the term and the fields on that instruction. -/
structure Row {S : Sig} {C I : Type} (d : I → Option (Inst S C)) where
  name  : String
  Γ     : List Ty
  t     : Stmt S C Γ
  instr : Env Γ → I
  disp  : ∀ env : Env Γ, d (instr env) = some ⟨Γ, t, env⟩

end LIFT.ISem

namespace LIFT.ISemReify

/-! ## The terms and the dispatch of a generated module -/

/-- `isem_term NAME : T := v`: a generated module's term, declared as the reifier declares the terms it reads
(`isem_reify`: reducibility hints `abbrev`, compiled), so that a term written as source and read back is the same
kind of constant as one the reifier adds. -/
syntax (name := isemTerm) "isem_term " ident " : " term " := " term : command

@[command_elab isemTerm] def elabIsemTerm : CommandElab := fun stx => do
  let declName := (← getCurrNamespace) ++ stx[1].getId
  liftTermElabM do
    let ty ← elabType stx[3]
    let v ← elabTermEnsuringType stx[5] ty
    synthesizeSyntheticMVarsNoPostponing
    let ty ← instantiateMVars ty
    let v ← instantiateMVars v
    if ty.hasMVar || v.hasMVar then throwError "isem_term: {declName} is not fully determined"
    addDecl (.defnDecl (mkDefinitionValEx declName [] ty v .abbrev .safe [declName]))
    compileDecls #[declName]
    enableRealizationsForConst declName

/-- `isem_dispatch sig cause semOf semRows : I where rows`, each row `| NAME (x₁ : T₁) … => instr`, for terms
`sem_NAME` of the current namespace that already exist (a generated module's):
- `semOf : I → Option (Inst sig cause)`, the term and the fields of an instruction, `none` outside the table
  (as `isem_table`'s dispatch: the rows with no field first);
- `semRows : Array (Row semOf)`, the rows, each with the proof (`rfl`) that `semOf` gives its term;
- `sem_NAME.disp : ∀ x₁ …, semOf instr = some ⟨_, sem_NAME, env⟩`, the same per row (by `rfl`). -/
syntax (name := isemDispatch) "isem_dispatch " ident ident ident ident " : " term " where" (ppLine isemRow)+ : command

@[command_elab isemDispatch] def elabIsemDispatch : CommandElab := fun stx => do
  let S : Ident := ⟨stx[1]⟩
  let C : Ident := ⟨stx[2]⟩
  let semOfId : Ident := ⟨stx[3]⟩
  let rowsId : Ident := ⟨stx[4]⟩
  let I : Term := ⟨stx[6]⟩
  let rows := stx[8].getArgs
  let mut altsNoField : Array (TSyntax ``Lean.Parser.Term.matchAlt) := #[]
  let mut alts : Array (TSyntax ``Lean.Parser.Term.matchAlt) := #[]
  let mut entries : Array Term := #[]
  let mut disps : Array (String × Array Ident × Array Term × Term × Term) := #[]
  for row in rows do
    let name := row[1].getId.toString
    let fields : Array Ident := row[2].getArgs.map fun fld => ⟨fld[1]⟩
    let instr : Term := ⟨row[4]⟩
    let semId := mkIdent (Name.mkSimple ("sem_" ++ name))
    let envT ← fields.foldrM (fun x acc => `(LIFT.ISem.Env.cons $x $acc)) (← `(LIFT.ISem.Env.nil))
    let alt ← `(Lean.Parser.Term.matchAltExpr| | $instr => some ⟨_, $semId, $envT⟩)
    if fields.isEmpty then altsNoField := altsNoField.push alt else alts := alts.push alt
    let instrFn ← `(fun (env : LIFT.ISem.Env (LIFT.ISem.Stmt.ctx $semId)) => (match env with | $envT => $instr))
    let dispFn ← `(fun (env : LIFT.ISem.Env (LIFT.ISem.Stmt.ctx $semId)) => (match env with | $envT => rfl))
    entries := entries.push (← `(LIFT.ISem.Row.mk $(quote name) (LIFT.ISem.Stmt.ctx $semId) $semId $instrFn $dispFn))
    disps := disps.push (name, fields, row[2].getArgs.map fun fld => (⟨fld[3]⟩ : Term), instr, envT)
  alts := altsNoField ++ alts
  elabCommand (← `(def $semOfId (i : $I) : Option (LIFT.ISem.Inst $S $C) :=
    match i with
    $alts:matchAlt*
    | _ => none))
  elabCommand (← `(def $rowsId : Array (LIFT.ISem.Row $semOfId) := #[$entries,*]))
  -- each row's `disp`: the dispatch gives the row's term and fields
  for (name, fields, tys, instr, envT) in disps do
    let semId := mkIdent (Name.mkSimple ("sem_" ++ name))
    let dispId := mkIdent (Name.mkStr (Name.mkSimple ("sem_" ++ name)) "disp")
    let binders ← (fields.zip tys).mapM fun (x, t) => `(Lean.Parser.Term.bracketedBinderF| ($x : $t))
    elabCommand (← `(theorem $dispId $binders* : $semOfId $instr = some ⟨_, $semId, $envT⟩ := rfl))

end LIFT.ISemReify

namespace LIFT.ISemReify

/-- `isem_prove_terms cfg` proves `model s instr = run t env s` as `isem_prove cfg [t]` does, unfolding every
term (constant of type `Stmt …`) of the goal: G1's proof procedure, on a term given by another source (the
cross-check of a generated module's term against a hand-written model, RISC-V's `RV32_Arch_Model/Exec.lean`). -/
syntax (name := isemProveTerms) "isem_prove_terms " ident : tactic

@[tactic isemProveTerms] def evalIsemProveTerms : Tactic.Tactic := fun stx => do
  let cfgName ← realizeGlobalConstNoOverloadWithInfo stx[1]
  let cfg ← unsafe evalConstCheck Config ``Config cfgName
  let g ← Tactic.getMainGoal
  let (_, g) ← g.intros
  let terms ← g.withContext do stmtConsts (← instantiateMVars (← g.getType))
  proveLoop cfg (proofNames cfg terms) g
  Tactic.replaceMainGoal []

end LIFT.ISemReify

namespace LIFT.ISemReify

/-- `isem_row_eqs d sound`: for each row of the dispatch `d` (each theorem `sem_NAME.disp` of the current
namespace about `d`), the row's equation `sem_NAME.eq : ∀ x₁ … s, f s instr = run sem_NAME env s`, proved by
`sound : d i = some x → ∀ s, f s i = run x.t x.env s` applied to `sem_NAME.disp`. These are the theorems the
reifier adds per row (`isem_reify`), for a model defined by its terms (RISC-V's `RV32_Arch_Model.execute`, milestone
G5a, whose `sound` holds by definition). -/
syntax (name := isemRowEqs) "isem_row_eqs " ident ident : command

@[command_elab isemRowEqs] def elabIsemRowEqs : CommandElab := fun stx => do
  liftTermElabM do
    let d ← realizeGlobalConstNoOverloadWithInfo stx[1]
    let snd ← realizeGlobalConstNoOverloadWithInfo stx[2]
    let ns ← getCurrNamespace
    let env ← getEnv
    let mut disps : Array Name := #[]
    for (n, ci) in env.constants.toList do
      if n.getPrefix.getPrefix == ns && n.getString! == "disp" && (n.getPrefix.getString!.startsWith "sem_") then
        if ci.type.getUsedConstants.contains d then disps := disps.push n
    disps := disps.qsort (·.toString < ·.toString)
    for dn in disps do
      let dty ← inferType (Lean.mkConst dn)
      let thm ← forallTelescopeReducing dty fun fs _ => do
        let h := mkAppN (Lean.mkConst dn) fs
        let p ← mkAppM snd #[h]
        let pty ← inferType p
        -- the projections of the row's `Inst` reduce (`⟨_, t, env⟩.t` is `t`)
        let pty ← Meta.transform pty (post := fun e => do
          if let some r ← reduceProj? e then return .done r
          if e.isApp && e.getAppFn.isConst then
            if let some r ← unfoldDefinition? e then
              if (← getProjectionFnInfo? e.getAppFn.constName!).isSome then return .visit r
          return .continue)
        let ty ← mkForallFVars fs pty
        let v ← mkLambdaFVars fs p
        return (ty, v)
      let thmName := dn.getPrefix ++ `eq
      addDecl (.thmDecl { name := thmName, levelParams := [], type := thm.1, value := thm.2, all := [thmName] })

end LIFT.ISemReify

