/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the reifier's proof for a second model (the bridge, milestone G2)

G1's reifier (`ISemReify.lean`) reads a reference model's instruction into an `ISem` term and
proves `model s instr = run t env s`. The bridge proves the same kind of equation for the same
term against a *second* model: its step on the instruction equals the term run on the second
model's state through its own interface (RISC-V: Sail's `execute` and `sailIface`,
`LIFTRV32Sail/Sail_Bridge/ISemSailTerms.lean`). The term is not read again: the bridge only proves.

A second model may be monadic and partial (Sail's model is a state-and-exception monad over hash
maps; a read of a register missing from the map fails, an assertion may fail), so its equation
holds under hypotheses: a relation to the reference state, and the instruction's side condition.
The configuration (`BridgeConfig`) names:
- the reifier's `Config` for the second model: its run function (the right side), its simp set
  (definitions to unfold and lemmas to rewrite with), its memory calls;
- `hypUnfold`: definitions to unfold in the hypotheses (a side condition given per instruction);
- `hypLemmas`: lemmas whose first explicit arguments are hypotheses, for example "under the
  relation, this register read returns that value". Each is applied to every hypothesis, and to
  every pair of hypotheses, of the goal (`mkAppM`); each instance that type-checks is a rewrite
  rule of the proof.

**The proof** (`isem_bridge cfg`, a tactic, on a goal `model s instr = run t env s` with the
hypotheses in context) is G1's: both sides are simplified with the same set (the configuration's,
the instances above, the hypotheses, and `ISem`'s meaning with the term unfolded), the privilege is
cased on where a branch reads it (`Config.privRead`, milestone M4), every `if` is split on, every
remaining memory call is case-split on its result, and each case closes by reflexivity. Nothing is trusted: the kernel checks the proof, and a wrong term leaves a case open,
which fails the tactic (`#isem_bridge_refuses` is the control that checks this on wrong pairings).

`isem_unfold` unfolds the terms in a goal, for proofs about a term's structure (RISC-V: that every
access of a term satisfies the side condition, `ISemSailTerms.lean`).

**Why rewriting.** The second model's monad is stepped through by lemmas proved once (a `bind`
applied to a state is a `match` on the first action's result; each primitive action under the
relation returns a value and a state), never by unfolding the monad's `bind` inside the proof: the
kernel then checks rewrites, and never evaluates hash-map operations.
-/
import Lean
import LIFT.ISemReify

open Lean Meta Elab Tactic

namespace LIFT.ISemReify

/-- The reifier's configuration for a second model, with what its hypotheses need. -/
structure BridgeConfig extends Config where
  /-- definitions to unfold in the hypotheses -/
  hypUnfold : Array Name := #[]
  /-- lemmas to apply to the hypotheses; their instances are rewrite rules -/
  hypLemmas : Array Name := #[]
  deriving Inhabited

/-- A simp context from definitions and theorems (`names`), proofs (`extra`) and hypotheses. -/
def mkBridgeCtx (names : Array Name) (extra : Array Expr) (hyps : Array Expr) : MetaM Simp.Context := do
  let mut thms : SimpTheorems := {}
  for n in names do
    let info ← getConstInfo n
    if info matches .thmInfo _ then thms ← thms.addConst n
    else thms ← thms.addDeclToUnfold n
  for i in [:extra.size] do
    thms ← thms.add (.other (Name.mkSimple s!"bridge_inst_{i}")) #[] extra[i]!
  for h in hyps do
    thms ← thms.add (.fvar h.fvarId!) #[] h
  Simp.mkContext (config := { maxSteps := 1000000 }) (simpTheorems := #[thms])
    (congrTheorems := ← getSimpCongrTheorems)

/-- The constants of type `Stmt …` that occur in `e`: the terms to unfold. -/
def stmtConsts (e : Expr) : MetaM (Array Name) := do
  let mut out := #[]
  for c in e.getUsedConstants do
    let info ← getConstInfo c
    if info.type.isAppOf ``LIFT.ISem.Stmt then
      out := out.push c
  return out

/-- The instances of `hypLemmas` on the hypotheses `hs` (one hypothesis, or two in order). -/
def hypInstances (lemmas : Array Name) (hs : Array Expr) : MetaM (Array Expr) := do
  let mut out := #[]
  for l in lemmas do
    for h in hs do
      if let some p ← observing? (mkAppM l #[h]) then out := out.push p
      for h2 in hs do
        if h2 != h then
          if let some p ← observing? (mkAppM l #[h, h2]) then out := out.push p
  return out

/-- The Prop hypotheses of `g`'s context. -/
def propHyps (g : MVarId) : MetaM (Array Expr) := g.withContext do
  (← getLCtx).getFVars.filterM fun x => do isProp (← inferType x)

/-- Close `g`: simplify, split every `if`, case-split every remaining memory call, close each case
by reflexivity. -/
partial def bridgeLoop (cfg : BridgeConfig) (names : Array Name) (extra : Array Expr) (g : MVarId) :
    MetaM Unit := do
  let hyps ← propHyps g
  let ctx ← g.withContext <| mkBridgeCtx names extra hyps
  let simps := #[← Simp.getSimprocs]
  let (some g, _) ← g.withContext <| simpTarget g ctx simps | return
  -- a branch on the privilege (`Config.privRead`): case on it first, as `proveLoop` does
  if let some pr ← g.withContext do privBranch? cfg.toConfig (← instantiateMVars (← g.getType)) then
    if let some gs ← privCasesGoals cfg.toConfig g pr then
      for sg in gs do bridgeLoop cfg names extra sg
      return
  if let some (s₁, s₂) ← splitIfTarget? g then
    bridgeLoop cfg names extra s₁.mvarId
    bridgeLoop cfg names extra s₂.mvarId
    return
  let tgt ← instantiateMVars (← g.getType)
  trace[isem.reify] "bridge goal{indentExpr tgt}"
  let call? := (findCall cfg.memRead tgt).orElse fun _ => findCall cfg.memWrite tgt
  if let some call := call? then
    let (fvs, g') ← g.generalize #[{ expr := call, xName? := `r }]
    for sg in ← g'.cases fvs[0]! do
      bridgeLoop cfg names extra sg.mvarId
    return
  try g.refl
  catch _ =>
    throwError "isem_bridge: the proof did not close:{indentD (MessageData.ofGoal g)}"

/-- `isem_bridge cfg` proves a goal `model s instr = run t env s` from the hypotheses in context,
with the bridge configuration `cfg` (see the module header). The term `t` is the constant of type
`Stmt …` in the goal, unfolded. -/
syntax (name := isemBridge) "isem_bridge " ident : tactic

@[tactic isemBridge] def evalIsemBridge : Tactic := fun stx => do
  let cfgName ← realizeGlobalConstNoOverloadWithInfo stx[1]
  let cfg ← unsafe evalConstCheck BridgeConfig ``BridgeConfig cfgName
  -- unfold the side conditions in the hypotheses
  if !cfg.hypUnfold.isEmpty then
    let ids := cfg.hypUnfold.map mkIdent
    evalTactic (← `(tactic| try simp only [$[$ids:ident],*] at *))
  let g ← getMainGoal
  g.withContext do
    let terms ← stmtConsts (← instantiateMVars (← g.getType))
    let hyps ← propHyps g
    let extra ← hypInstances cfg.hypLemmas hyps
    trace[isem.reify] "bridge: {extra.size} instances of the hypothesis lemmas, terms {terms}"
    bridgeLoop cfg (proofNames cfg.toConfig terms) extra g
  replaceMainGoal []

/-- `isem_unfold` unfolds every term (constant of type `Stmt …`) in the goal, for proofs that follow
a term's structure (for example a predicate defined by recursion on `Stmt`). -/
syntax (name := isemUnfold) "isem_unfold" : tactic

@[tactic isemUnfold] def evalIsemUnfold : Tactic := fun _ => do
  let g ← getMainGoal
  let terms ← g.withContext do stmtConsts (← instantiateMVars (← g.getType))
  let mut g := g
  for t in terms do
    g ← g.withContext <| g.deltaTarget (· == t)
  replaceMainGoal [g]

/-- `#isem_bridge_refuses cfg goal`, the control: `goal` is a wrong pairing (a model's instruction
and another instruction's term, with the hypotheses as binders), and `isem_bridge cfg` must fail on
it with an open case. The command fails if the bridge proves it, or fails for another reason. -/
syntax (name := isemBridgeRefuses) "#isem_bridge_refuses " ident ppSpace term : command

@[command_elab isemBridgeRefuses] def elabIsemBridgeRefuses : Command.CommandElab := fun stx => do
  let cfgId : Ident := ⟨stx[1]⟩
  let goalStx : Term := ⟨stx[2]⟩
  Command.liftTermElabM do
    let goal ← Term.elabTerm goalStx (some (mkSort .zero))
    Term.synthesizeSyntheticMVarsNoPostponing
    let goal ← instantiateMVars goal
    let mvar ← mkFreshExprMVar goal
    let tac ← `(tactic| (intros; isem_bridge $cfgId))
    let proved ← try
        let gs ← Tactic.run mvar.mvarId! (Tactic.evalTactic tac)
        pure gs.isEmpty
      catch e =>
        let msg ← e.toMessageData.toString
        unless (msg.splitOn "the proof did not close").length > 1 do throw e
        pure false
    if proved then throwError "#isem_bridge_refuses: the bridge proved a wrong pairing"
    logInfo "isem_bridge refused the pairing (a case stays open), as it must"

end LIFT.ISemReify
