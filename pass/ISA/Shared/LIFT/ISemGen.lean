/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: specializing the `ISem` compiler on each term (milestone G3)

`compileRun F t` (`ISemCompile.lean`) runs a term's code by walking the term: fine for proofs, slow to
run. As LiveHD's TV route does with `reify_design` (`formal/lean/LeanSemanticPrimitives/Compiler/
ReifyGen.lean`), the command `isem_gen` specializes the compiler on each closed term at elaboration
time and emits a plain Lean function, with its proof:

    isem_gen <F> forms <P> unfolding <h₁> … <hₖ> for <sem_A> … <sem_Z>

For each term `sem_NAME : Stmt S C Γ` (a constant) it emits, in the current namespace:
- `gen_NAME {ρ} (f0 : Word w₀) … (c : χ) (s : τ) (k : Outcome C S.xlen → τ → ρ) (kf : Unit → ρ) : ρ`,
  `@[inline]` and `@[irreducible]` (proofs use it through `gen_NAME.eq`, never by unfolding it): the
  code of the term in continuation style (`compileK`) with the fields `f0 …` as arguments,
  straight-line machine code (`if`s and `match`es only where the term branches or a memory access may
  decline), each branch ending in `k o s'` or `kf ()`; inlined into a caller that passes its own
  continuations, no outcome or state is built where the branches join;
- `gen_NAME.eq : gen_NAME f0 … c s k kf = compileRunK F ρ fm sem_NAME (REnv.cons f0 …) c s k kf`, proved by
  `rfl`: the kernel checks it. So nothing the command does is trusted; a wrong specialization fails the
  build.

**The fields' forms** (`forms <P>`, optional): `P : Ty → FForm` is the engine's promise about each
field's word by the field's sort (`sext`: the field sign-extended; `shl v`: the field shifted up by `v`);
the command applies it to each term's fields and specializes the compiler on that list `fm`, which
`gen_NAME.eq` then names, so a caller of `gen_NAME` proves the promise (`REnv.Holds`) for the words it
passes and the term's fields are their values through the forms (`REnv.absF`). Without it, every field
is `low`.

**How it specializes** (`peval`): it partially evaluates `compileRunK F ρ fm sem_NAME (REnv.cons f0 …) c s
k kf`, with the fields, the context, the state and the continuations as free variables. It unfolds only
the compiler's own functions (`compileRunK`, `compileK`, `compileE`, the `WK` operators, `REnv.get`, the
option helpers),
`F` and the helpers named after `unfolding` (the target's own dispatchers and the ISA's `Sig`), and the
projections of plain structures; it reduces `if`s whose condition is closed (the widths, which are
literals in a closed term) and `match`es on closed values, folds closed `UInt32` and `UInt64` values to
literals, and specializes inside a projection whose structure is not a constructor (a 64-bit word's
`toBitVec`, which `whnf` leaves as a projection). Everything else, the machine operations and the target's reads and writes, stays as calls.
It refuses a term whose code is `none` (a constructor the compiler does not compile) and a result that
still contains the compiler's functions.
-/
import Lean
import LIFT.ISemCompile

namespace LIFT.ISem.Gen

open Lean Meta Elab Command Term

/-- The compiler's functions, which the specializer unfolds. -/
def compilerNames : List Name :=
  [``compileRunK, ``compileK, ``compileRun, ``compileS, ``compileE, ``sextVar?, ``shlVar?, ``formOf, ``FForm.val,
   ``WK.shr, ``WK.sextS, ``WK.concatS, ``opt2, ``opt3, ``Option.map, ``REnv.get, ``WK.of, ``WK.low2,
   ``WK.low1, ``WK.full2, ``WK.cmp, ``WK.shift, ``WK.zext, ``WK.sext, ``WK.extract, ``WK.concat,
   ``WK.ofBool, ``WK.bit, ``WK.T, ``Rep, ``Word, ``LIFT.ISem.Sig, ``Expr.litBits?]

/-- The compiler's functions that must not be left in a specialized function. -/
def residueNames : List Name :=
  [``compileRunK, ``compileK, ``compileRun, ``compileS, ``compileE, ``sextVar?, ``shlVar?, ``formOf, ``FForm.val,
   ``WK.shr, ``WK.sextS, ``WK.concatS, ``opt2, ``opt3, ``REnv.get, ``WK.of, ``WK.low2, ``WK.low1,
   ``WK.full2, ``WK.cmp, ``WK.shift, ``WK.zext, ``WK.sext, ``WK.extract, ``WK.concat, ``WK.ofBool, ``WK.bit,
   ``Expr.litBits?]

/-- A closed `UInt32` or `UInt64` value as a literal (the kernel checks the `rfl` proof, so the evaluation
is not trusted). -/
def foldConst (e : Lean.Expr) : MetaM (Option Lean.Expr) := do
  if e.hasFVar || e.hasMVar || e.isAppOf ``OfNat.ofNat then return none
  let ty ← whnfR (← inferType e)
  if ty.isConstOf ``UInt32 then
    let v ← unsafe evalExpr UInt32 (Lean.mkConst ``UInt32) e
    return some (mkApp3 (Lean.mkConst ``OfNat.ofNat [0]) (Lean.mkConst ``UInt32) (mkRawNatLit v.toNat)
      (mkApp (Lean.mkConst ``UInt32.instOfNat) (mkRawNatLit v.toNat)))
  if ty.isConstOf ``UInt64 then
    let v ← unsafe evalExpr UInt64 (Lean.mkConst ``UInt64) e
    return some (mkApp3 (Lean.mkConst ``OfNat.ofNat [0]) (Lean.mkConst ``UInt64) (mkRawNatLit v.toNat)
      (mkApp (Lean.mkConst ``UInt64.instOfNat) (mkRawNatLit v.toNat)))
  return none

/-- Partial evaluation with the unfolding restricted to `allowed` (see the module header). -/
partial def peval (allowed : Name → Bool) (e : Lean.Expr) : MetaM Lean.Expr := do
  let env ← getEnv
  let pred : Config → ConstantInfo → CoreM Bool := fun _ info =>
    pure (allowed info.name || (``FIface).isPrefixOf info.name ||
      (match env.getProjectionFnInfo? info.name with
       | some p => !isClass env p.ctorName.getPrefix
       | none => false))
  let e ← withCanUnfoldPred pred (whnf e)
  match e with
  | .mdata _ b => peval allowed b
  | .letE _ _ v b _ => peval allowed (b.instantiate1 v)
  | .lam .. => lambdaTelescope e fun xs b => do mkLambdaFVars xs (← peval allowed b)
  | .app .. =>
    if let some c ← foldConst e then return c
    let f := e.getAppFn
    let args := e.getAppArgs
    -- an `if` on a closed condition (a width test)
    if f.isConstOf ``ite && args.size == 5 && !args[1]!.hasFVar then
      let b ← whnf (mkApp2 (Lean.mkConst ``Decidable.decide) args[1]! args[2]!)
      if b.isConstOf ``Bool.true then return ← peval allowed args[3]!
      if b.isConstOf ``Bool.false then return ← peval allowed args[4]!
    -- a field of the environment
    if f.isConstOf ``REnv.get then
      let r ← whnf e
      if r != e then return ← peval allowed r
    -- a `match` on closed values (the target's dispatch on the access size)
    if let .const fn _ := f then
      if let some mi ← getMatcherInfo? fn then
        let ds := args.extract (mi.numParams + 1) (mi.numParams + 1 + mi.numDiscrs)
        if ds.all (fun d => !d.hasFVar) then
          if let .reduced r ← reduceMatcher? e then return ← peval allowed r
    let args' ← args.mapM (peval allowed)
    let e' := mkAppN f args'
    if args' == args then return e'
    let e'' ← withCanUnfoldPred pred (whnf e')
    if e'' == e' then
      -- the arguments are normalized now (a kind `WK.of w` became `.u32`): fold a closed value
      if let some c ← foldConst e' then return c
      return e'
    else peval allowed e''
  -- a projection whose structure is not a constructor (`p.toBitVec` of a 64-bit word, which `whnf` gives as a
  -- projection): the structure is specialized as any argument is
  | .proj s i b =>
    let b' ← peval allowed b
    if b' == b then return e
    let e' := Lean.Expr.proj s i b'
    let e'' ← withCanUnfoldPred pred (whnf e')
    if e'' == e' then return e' else peval allowed e''
  | _ => return e

/-- The sorts of a context `[t₀, …]`. -/
partial def ctxTys (g : Lean.Expr) : MetaM (List Lean.Expr) := do
  let g ← whnf g
  if g.isAppOfArity ``List.cons 3 then return g.appFn!.appArg! :: (← ctxTys g.appArg!) else return []

/-- The form of a field of sort `t` under the policy `P` (a constructor of `FForm` with literal
arguments), `low` without one. -/
def sortForm (P : Option Lean.Expr) (t : Lean.Expr) : MetaM Lean.Expr := do
  let some P := P | return Lean.mkConst ``FForm.low
  let f ← whnf (mkApp P t)
  let ok := f.isConstOf ``FForm.low || f.isConstOf ``FForm.sext ||
    (f.isAppOfArity ``FForm.shl 1 && !f.appArg!.hasFVar && !f.appArg!.hasMVar)
  unless ok do throwError "isem_gen: the form of a field of sort {t} is not a constructor: {f}"
  return f

/-- Specialize `compileRunK F` on the term `tn`; emit `gen_NAME` and `gen_NAME.eq`. Returns the size of
the body. -/
def genOne (F : Lean.Expr) (P : Option Lean.Expr) (extra : List Name) (tn : Name) (ns : Name) : TermElabM Nat := do
  let tE := Lean.mkConst tn
  let ty ← whnf (← inferType tE)
  unless ty.isAppOfArity ``Stmt 3 do throwError "isem_gen: {tn} is not an ISem term"
  let ts ← ctxTys ty.appArg!
  let fty ← whnf (← inferType F)
  unless fty.isAppOfArity ``FIface 4 do throwError "isem_gen: the target is not an FIface"
  let χ := fty.appFn!.appArg!
  let τ := fty.appArg!
  let fieldDecls ← ts.toArray.mapIdxM fun i t => do
    let fT ← whnf (mkApp (Lean.mkConst ``Rep) t)
    pure (Name.mkSimple s!"f{i}", fun _ => pure fT)
  -- the fields' forms: the engine's policy `P` on each field's sort (all `low` without one)
  let fms ← ts.mapM fun t => (sortForm P t : MetaM Lean.Expr)
  let fmE ← mkListLit (Lean.mkConst ``FForm) fms
  -- the continuations' types: `Outcome C S.xlen → τ → ρ` and `Unit → ρ`
  let oTy ← mkAppM ``Outcome #[fty.appFn!.appFn!.appArg!, ← mkAppM ``Sig.xlen #[fty.appFn!.appFn!.appFn!.appArg!]]
  withLocalDecl `ρ .implicit (Lean.mkSort 1) fun ρ => do
  withLocalDeclsD fieldDecls fun fs => do
  withLocalDeclD `c χ fun c => do
  withLocalDeclD `s τ fun s => do
    let kTy ← mkArrow oTy (← mkArrow τ ρ)
    let kfTy ← mkArrow (Lean.mkConst ``Unit) ρ
    withLocalDeclD `k kTy fun k => do
    withLocalDeclD `kf kfTy fun kf => do
    let mut renv ← mkAppOptM ``REnv.nil #[]
    for i in [0:fs.size] do
      let j := fs.size - 1 - i
      renv ← mkAppOptM ``REnv.cons #[ts[j]!, none, fs[j]!, renv]
    let rhs ← mkAppOptM ``compileRunK #[none, none, none, none, F, ρ, fmE, none, tE, renv, c, s, k, kf]
    let rhs ← instantiateMVars rhs
    let fName := F.getAppFn.constName?.getD Name.anonymous
    let allowed : Name → Bool := fun nm =>
      compilerNames.any (·.isPrefixOf nm) || extra.any (·.isPrefixOf nm) || tn.isPrefixOf nm ||
        fName.isPrefixOf nm
    let body ← peval allowed rhs
    -- not compiled: `compileK`'s outer `none` (the code is then `kf ()`)
    let code ← peval allowed (← mkAppOptM ``compileK #[none, none, none, none, F, ρ, fmE, none, tE])
    if code.isAppOf ``Option.none then throwError "isem_gen: {tn} is not compiled (its code is `none`)"
    let used := body.getUsedConstants
    if let some r := residueNames.find? used.contains then
      throwError "isem_gen: the specialization of {tn} still calls {r}"
    let base := tn.getString!
    let short := if base.startsWith "sem_" then (base.drop 4).toString else base
    let gName := ns ++ Name.mkSimple ("gen_" ++ short)
    let args := #[ρ] ++ fs ++ #[c, s, k, kf]
    let val ← mkLambdaFVars args body
    let gTy ← inferType val
    let dv : DefinitionVal :=
      { name := gName, levelParams := [], type := gTy, value := val, hints := .regular 0, safety := .safe }
    addDecl (.defnDecl dv)
    -- `@[inline]` before compiling: the compiler records at compile time whether a function may be
    -- inlined into its callers (the engine's step), where the records it takes then disappear
    match Compiler.setInlineAttribute (← getEnv) gName .inline with
    | .ok env => setEnv env
    | .error err => throwError "isem_gen: {err}"
    compileDecl (.defnDecl dv)
    -- irreducible to elaboration: its meaning is `gen_NAME.eq`, so a goal that mentions it never makes
    -- `whnf` run its body (whose `UInt32` constants would be evaluated); the kernel ignores this
    setReducibilityStatus gName .irreducible
    addDocStringCore gName s!"The code of `{tn}`, specialized by `isem_gen` (generated)."
    let lhs := mkAppN (Lean.mkConst gName) args
    let thmTy ← mkForallFVars args (← mkEq lhs rhs)
    let prf ← mkLambdaFVars args (← mkEqRefl lhs)
    let tv : TheoremVal := { name := gName ++ `eq, levelParams := [], type := thmTy, value := prf }
    addDecl (.thmDecl tv)
    addDocStringCore (gName ++ `eq) s!"`gen_{short}` is `compileRun` of `{tn}` (kernel-checked, `rfl`)."
    return body.approxDepth.toNat

/-- `isem_gen <F> [forms <P>] unfolding <helpers> for <terms>` (module header). -/
syntax (name := isemGen) "isem_gen " ident (" forms " ident)? " unfolding" (ppSpace ident)* " for" (ppSpace ident)+ : command

@[command_elab isemGen]
def elabIsemGen : CommandElab := fun stx => do
  match stx with
  | `(command| isem_gen $f:ident $[forms $p?:ident]? unfolding $hs:ident* for $ts:ident*) => do
    let ns ← getCurrNamespace
    let t0 ← IO.monoMsNow
    let n ← liftTermElabM do
      let F ← elabTerm f none
      let P ← p?.mapM fun p => elabTerm p none
      let extra ← hs.toList.mapM fun h => realizeGlobalConstNoOverloadWithInfo h.raw
      let mut n : Nat := 0
      for t in ts do
        let tn ← realizeGlobalConstNoOverloadWithInfo t.raw
        discard <| genOne F P extra tn ns
        n := n + 1
      pure n
    let t1 ← IO.monoMsNow
    logInfo m!"isem_gen: {n} functions and their proofs emitted ({t1 - t0} ms)"
  | _ => throwUnsupportedSyntax

end LIFT.ISem.Gen
