/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: reading a second, monadic model into `ISem` (milestone G5a)

G1's reifier (`ISemReify.lean`) reads a reference model whose instructions are plain functions on a state
(RISC-V: `RV32_Arch_Model`, written by hand) into `ISem` terms. G2's bridge (`ISemBridge.lean`) proves a second,
monadic model (RISC-V: Sail's own Lean output) equal to those terms. This module reads the second model
itself: each instruction's term comes from the second model's code, so the reference model's instruction
bodies can be the terms (RISC-V: `RV32_Arch_Model.execute` runs the term, `RV32_Arch_Model/Exec.lean`).

**The reading** (`readBody`) is G1's symbolic execution (`symExec`) on the second model, with what a monadic,
partial model needs:
- it runs under hypotheses (a relation to a state of the reference model, a side condition), unfolded and
  simplified with the reading's simp set (`ReadConfig.hypUnfold`); the configuration's lemmas applied to them
  (`hypLemmas`, as in the bridge's proof) step through the monad's primitive actions: a register read is the
  reference state's value, a write is stated through the second model's interface (`ReadConfig.iface2`);
- the expressions read the reference state (`Config.iface`, `Config.regRead`, `Config.csrs`), the effects
  are writes through the second interface (`Iface.wrReg`, `Iface.setPc`, `Iface.wrCsr`), and a memory access
  is the second interface's (`Iface.rdMem`, `Iface.wrMem`);
- a leaf is the monad's success `EStateM.Result.ok r st`; its result is recognized through
  `Config.toResult` (retire, a trap with or without a value, illegal, wait);
- the model's own actions on its state, where the reading covers them: a CSR read (`actCsrRead`, read as
  `rdcsr`), a CSR write (`actCsrWrite`, a write through the interface), the return from a trap handler
  (`actXret`, read as `xret`), and actions that do nothing on the states the reading covers (`noops`);
- a `match` on a function of the privilege (the second model's own privilege type, `privToSail a.priv`) is
  split on the privilege, as G1 splits a `match` on it;
- `simp` leaves a `decide`'s instance stated on the condition before it rewrote it; the reading
  re-synthesizes it (`normDecide`), so that the lemmas about `decide` apply;
- a branch whose two sides read to the same statement is that statement (Sail's FENCE: each case of its
  fence set retires);
- a memory access of a state that is a chain of writes on the current state (the model wrote an effect before
  its access, RV64's TLB fill before a load) is those writes, then the access on that state; a CSR read through
  the second interface of a state other than the one the expressions read (after a write or a store) is those
  writes, then `rdcsr` (RV64's SC reads its reservation check back). Readings that do neither are unchanged.

The reading is a program, and it is not trusted: what it produces is a term. That term is then
- written to a generated module as Lean source (`termSrc`, `isem_read_table` with `isem.read.emit`), so that
  the reference model's build needs no second model;
- checked against the generated module in the second model's build (`isem_read_table`, no option: the build
  fails if a term of the module is not the reading);
- proved equal to the second model's step on the instruction by the bridge's proof (`isem_bridge`, the
  kernel checks it; `isem_read_table … prove`).

The commands a generated module uses (`isem_term`, `isem_dispatch`, `isem_row_eqs`, `isem_prove_terms`) are in
`ISemTable.lean`, which the reference model's build imports without this module.
-/
import Lean
import LIFT.ISemTable

open Lean Meta Elab Command Term

namespace LIFT.ISemReify

/-- What the reading of a monadic second model needs (`readBody`), beyond the bridge's configuration. -/
structure ReadConfig extends BridgeConfig where
  /-- lemmas added to the simp set for the reading, and lemmas the reading leaves out of it -/
  readSimp : Array Name := #[]
  readExclude : Array Name := #[]
  /-- the interface of the state the second model runs on: its writes are stated through it -/
  iface2 : Name := .anonymous
  /-- the model's CSR read action `f c s` (read as `rdcsr`) -/
  actCsrRead : Name := .anonymous
  /-- the model's CSR write action `f c v s` (read as a write through `iface2`), and the success constructor
  of its result -/
  actCsrWrite : Name := .anonymous
  csrWriteOk : Name := .anonymous
  /-- the model's return from a trap handler `f … s` (read as `xret`) -/
  actXret : Name := .anonymous
  /-- actions that do nothing on the states the reading covers: `f … s` is read as `ok () s` -/
  noops : Array Name := #[]
  deriving Inhabited

/-! ## Simplification -/

/-- A simp context from definitions and theorems (`names`), hypotheses (free variables) and facts (proofs). -/
def mkCtxF (names : Array Name) (hyps : Array Expr) (facts : Array Expr) : MetaM Simp.Context := do
  let mut thms : SimpTheorems := {}
  for n in names do
    let info ← getConstInfo n
    if info matches .thmInfo _ then thms ← thms.addConst n
    else thms ← thms.addDeclToUnfold n
  for h in hyps do
    thms ← thms.add (.fvar h.fvarId!) #[] h
  for i in [:facts.size] do
    thms ← thms.add (.other (Name.mkSimple s!"isem_fact_{i}")) #[] facts[i]!
  Simp.mkContext (config := { maxSteps := 1000000 }) (simpTheorems := #[thms])
    (congrTheorems := ← getSimpCongrTheorems)

/-- Each `decide p` with the instance synthesized for `p` as it stands. `simp` rewrites `p` and leaves the
instance stated on the condition before, which lemmas about `decide` then do not match. The result is
definitionally equal (`Decidable p` is a subsingleton); the reading only reads it. -/
def normDecide (e : Expr) : MetaM Expr :=
  Meta.transform e (post := fun x => do
    if x.isAppOfArity ``Decidable.decide 2 && !x.hasLooseBVars then
      let p := x.getArg! 0
      if let some i ← (synthInstance? (mkApp (mkConst ``Decidable) p) : MetaM (Option Expr)) then
        if i != x.getArg! 1 then return .done (mkApp2 (mkConst ``Decidable.decide) p i)
    return .continue)

/-- Simplify `e` with `names`, the facts and the hypotheses `hs`, then once more after `normDecide`. -/
def simpRead (names : Array Name) (facts : Array Expr) (e : Expr) (hs : Array Expr := #[]) : MetaM Expr := do
  let sctx ← mkCtxF names hs facts
  let methods := Simp.mkDefaultMethodsCore #[← Simp.getSimprocs]
  let (r, _) ← Simp.main e sctx (methods := methods)
  let e1 ← instantiateMVars r.expr
  let e2 ← normDecide e1
  if e2 == e1 then return e1
  let (r2, _) ← Simp.main e2 sctx (methods := methods)
  instantiateMVars r2.expr

/-- The hypothesis `h` with its type simplified by `names` (the side condition unfolded, in the reading's
normal form, so that the lemmas applied to it match the model's simplified code). -/
def simpHyp (names : Array Name) (h : Expr) : MetaM Expr := do
  let ty ← instantiateMVars (← inferType h)
  let ctx ← mkCtxF names #[] #[]
  let (r, _) ← Simp.main ty ctx (methods := Simp.mkDefaultMethodsCore #[← Simp.getSimprocs])
  match r.proof? with
  | some p => mkEqMP p h
  | none => if r.expr == ty then pure h else mkExpectedTypeHint h r.expr

/-! ## The reading -/

/-- What the reading knows while it reads one instruction: the reifier's context (the expressions read
`s0` through `Config.iface`; `cur` is the second model's current state), the reading's configuration, its
simp set and its facts (the simplified hypotheses and the lemma instances on them). -/
structure RCtx where
  base : Ctx
  rcfg : ReadConfig
  names : Array Name
  facts : Array Expr

abbrev RM := ReaderT RCtx MetaM

def liftM {α : Type} (x : M α) : RM α := fun c => x.run c.base

def simpR (e : Expr) (hs : Array Expr := #[]) : RM Expr := do
  let c ← read
  simpRead c.names c.facts e hs

def rE (e : Expr) : RM Expr := liftM (reifyE e)

def withVar {α : Type} (v : Expr) (ty : Expr) (x : RM α) : RM α :=
  withReader (fun c => { c with base := { c.base with vars := #[v] ++ c.base.vars, tys := #[ty] ++ c.base.tys } }) x

def withCur {α : Type} (s : Expr) (x : RM α) : RM α :=
  withReader (fun c => { c with base := { c.base with cur := s } }) x

/-- The effects of the state `st`: a chain of writes on the current state through the second interface. -/
partial def readEffects (st k : Expr) : RM Expr := do
  let ctx := (← read).base
  if st == ctx.cur then return k
  let args := st.getAppArgs
  if st.isAppOfArity ``LIFT.ISem.Iface.wrReg 7 then
    readEffects args[4]! (← liftM (mkS ``LIFT.ISem.Stmt.wreg #[← rE args[5]!, ← rE args[6]!, k]))
  else if st.isAppOfArity ``LIFT.ISem.Iface.setPc 6 then
    readEffects args[4]! (← liftM (mkS ``LIFT.ISem.Stmt.setpc #[← rE args[5]!, k]))
  else if st.isAppOfArity ``LIFT.ISem.Iface.wrCsr 7 then
    readEffects args[4]! (← liftM (mkS ``LIFT.ISem.Stmt.wrcsr #[← rE args[5]!, ← rE args[6]!, k]))
  else throwError "isem_read: not a chain of writes on the current state:{indentExpr st}"

/-- The first `match` (outside binders) on the privilege before the instruction, or on a function of it
(the second model's own privilege type): the privilege read. -/
partial def findPrivMatchR (e : Expr) : RM (Option Expr) := do
  let ctx := (← read).base
  if ctx.cfg.privRead.isAnonymous then return none
  if let some ma ← matchMatcherApp? e then
    for d in ma.discrs do
      if isPrivRead ctx d then return some d
      if d.isApp && d.getAppNumArgs == 1 && isPrivRead ctx d.appArg! then return some d.appArg!
  match e with
  | .app f a => if let some d ← findPrivMatchR f then return some d else findPrivMatchR a
  | .mdata _ b => findPrivMatchR b
  | _ => return none

/-- The first application of `head` (outside binders) whose last argument is the state `st`. -/
def findAct (head : Name) (st : Expr) (e : Expr) : Option Expr :=
  if head.isAnonymous then none else
  findCallWhere head (fun c => c.getAppNumArgs > 0 && c.appArg! == st) e

/-- `ok v st` at the type of the monadic action `call`. -/
def okOf (call v st : Expr) : MetaM Expr := do
  let rty ← whnfR (← inferType call)
  unless rty.isAppOf ``EStateM.Result do throwError "isem_read: not a monadic action:{indentExpr call}"
  return mkAppN (mkConst ``EStateM.Result.ok rty.getAppFn.constLevels!) (rty.getAppArgs ++ #[v, st])

/-- A CSR read through the second interface (`Iface.rdCsr I st c`) of a state `st` other than the one the
expressions read (the current state after a store, or a chain of writes on it), in `e`. -/
def findStateCsrRead (s0 : Expr) (e : Expr) : Option Expr :=
  findCallWhere ``LIFT.ISem.Iface.rdCsr (fun c => c.getAppNumArgs == 6 && c.getArg! 4 != s0) e

/-- The `ISem` statement of the second model's result `e`. -/
partial def readStmt (e : Expr) (depth : Nat := 0) : RM Expr := do
  let ctx := (← read).base
  let rcfg := (← read).rcfg
  let cfg := ctx.cfg
  if depth > 64 then throwError "isem_read: more than 64 nested branches and actions; a condition does not simplify"
  let go (e : Expr) : RM Expr := readStmt e (depth + 1)
  -- a CSR read of a state the expressions do not read: the writes of that state, then `rdcsr` on it
  let stateRead (call : Expr) (e : Expr) : RM Expr := do
    let st := call.getArg! 4
    let cI ← rE (call.getArg! 5)
    let vty ← whnfR (← inferType call)
    let some w ← bvWidth vty | throwError "isem_read: a CSR read that is not a bit vector:{indentExpr call}"
    let k ← withLocalDeclD `v vty fun v => do
      let k ← withVar v (tyBv w) (withCur st (go (e.replace fun x => if x == call then some v else none)))
      liftM (mkS ``LIFT.ISem.Stmt.rdcsr #[cI, k])
    readEffects st k
  let e ← simpR e
  trace[isem.reify] "read{indentExpr e}"
  -- a `match` on the privilege: one branch per privilege, the last one the final `else`
  if let some d ← findPrivMatchR e then
    let mut branches : Array Expr := #[]
    for (ctor, _) in cfg.privCases do
      let eq ← mkEq d (mkConst ctor)
      let ek ← withLocalDeclD `h eq fun h => simpR e #[h]
      branches := branches.push (← go ek)
    let some last := branches.back? | throwError "isem_read: no privilege cases in the configuration"
    let mut t := last
    for i in (List.range (cfg.privCases.size - 1)).reverse do
      t ← liftM (do mkS ``LIFT.ISem.Stmt.ite #[← mkPrivEq cfg.privCases[i]!.2, branches[i]!, t])
    return t
  -- a branch
  if let some c ← findStmtIte e then
    -- its condition reads a CSR of a state the expressions do not read: that read first
    if let some call := findStateCsrRead ctx.s0 c then return ← stateRead call e
    let cI ← liftM (reifyP c)
    let eT ← withLocalDeclD `h c fun h => simpR e #[h]
    let eF ← withLocalDeclD `h (mkNot c) fun h => simpR e #[h]
    let tT ← go eT
    let tF ← go eF
    -- both sides the same statement: no branch
    if tT == tF then return tT
    return ← liftM (mkS ``LIFT.ISem.Stmt.ite #[cI, tT, tF])
  -- a memory read through the second interface: `Iface.rdMem I s n a`
  if let some call := findCall ``LIFT.ISem.Iface.rdMem e then
    let args := call.getAppArgs
    -- a read of a chain of writes on the current state: the writes, then the read on that state
    unless args[4]! == ctx.cur do return ← readEffects args[4]! (← withCur args[4]! (go e))
    let n := args[5]!
    let aI ← rE args[6]!
    let rty ← whnfR (← inferType call)
    let w8n := mkNatMul (mkNatLit 8) n
    return ← withLocalDeclD `v (mkApp (mkConst ``BitVec) w8n) fun v => do
      let ok := mkAppN (mkConst ``Except.ok rty.getAppFn.constLevels!) (rty.getAppArgs.push v)
      let k ← withVar v (tyBv w8n) (go (e.replace fun x => if x == call then some ok else none))
      liftM (mkS ``LIFT.ISem.Stmt.load #[n, aI, k])
  -- a memory write through the second interface: `Iface.wrMem I s n a v`
  if let some call := findCall ``LIFT.ISem.Iface.wrMem e then
    let args := call.getAppArgs
    -- a write to a chain of writes on the current state: the writes, then the write on that state
    unless args[4]! == ctx.cur do return ← readEffects args[4]! (← withCur args[4]! (go e))
    let n := args[5]!
    let aI ← rE args[6]!
    let dI ← rE args[7]!
    let pty ← whnfR (← inferType call)
    let rty := pty.getArg! 0
    let sty := pty.getArg! 1
    return ← withLocalDeclD `s sty fun s' => do
      let ok := mkApp (mkConst ``Option.none rty.getAppFn.constLevels!) (rty.getArg! 0)
      let pair := mkAppN (mkConst ``Prod.mk pty.getAppFn.constLevels!) #[rty, sty, ok, s']
      let k ← withCur s' (go (e.replace fun x => if x == call then some pair else none))
      liftM (mkS ``LIFT.ISem.Stmt.store #[n, aI, dI, k])
  -- the model's actions on its state
  for f in rcfg.noops do
    if let some call := findCall f e then
      let ok ← okOf call (mkConst ``Unit.unit) call.appArg!
      return ← go (e.replace fun x => if x == call then some ok else none)
  if let some call := findAct rcfg.actCsrRead ctx.cur e then
    let cI ← rE (call.getArg! 0)
    let rty ← whnfR (← inferType call)
    let vty := rty.getArg! 2
    let some w ← bvWidth vty | throwError "isem_read: a CSR read that is not a bit vector:{indentExpr call}"
    return ← withLocalDeclD `v vty fun v => do
      let ok ← okOf call v ctx.cur
      let k ← withVar v (tyBv w) (go (e.replace fun x => if x == call then some ok else none))
      liftM (mkS ``LIFT.ISem.Stmt.rdcsr #[cI, k])
  if let some call := findAct rcfg.actCsrWrite ctx.cur e then
    let rty ← whnfR (← inferType call)
    let vty := rty.getArg! 2
    let st := mkAppN (mkConst ``LIFT.ISem.Iface.wrCsr) #[ctx.S, ctx.C, ← inferType ctx.cur, mkConst rcfg.iface2,
      ctx.cur, call.getArg! 0, call.getArg! 1]
    let okc := rcfg.csrWriteOk
    let rT := if okc.isAnonymous then vty else vty.getArg! 0
    -- the write's value: a variable the rest must not use (reading it would fail on a free variable)
    return ← withLocalDeclD `r rT fun r => do
      let val := if okc.isAnonymous then r else mkAppN (mkConst okc vty.getAppFn.constLevels!) (vty.getAppArgs.push r)
      let ok ← okOf call val st
      go (e.replace fun x => if x == call then some ok else none)
  if let some call := findAct rcfg.actXret ctx.cur e then
    let rty ← whnfR (← inferType call)
    let vty := rty.getArg! 2
    let some w ← bvWidth vty | throwError "isem_read: a trap return whose pc is not a bit vector"
    let σc ← inferType ctx.cur
    return ← withLocalDeclD `v vty fun v => withLocalDeclD `s σc fun s' => do
      let ok ← okOf call v s'
      let k ← withVar v (tyBv w) (withCur s' (go (e.replace fun x => if x == call then some ok else none)))
      liftM (mkS ``LIFT.ISem.Stmt.xret #[k])
  -- a CSR read of a state the expressions do not read, left in the leaf
  if let some call := findStateCsrRead ctx.s0 e then return ← stateRead call e
  -- a leaf: `EStateM.Result.ok r st`
  let e := e.consumeMData
  unless e.isAppOfArity ``EStateM.Result.ok 5 do throwError "isem_read: not a result:{indentExpr e}"
  let r := e.getArg! 3
  let st := e.getArg! 4
  let xl := mkApp (mkConst ``LIFT.ISem.Sig.xlen) ctx.S
  let res (o : Expr) : Expr := mkApp (mkConst cfg.toResult) o
  if ← isDefEq r (res (mkApp2 (mkConst ``LIFT.ISem.Outcome.retire) ctx.C xl)) then
    return ← readEffects st (← liftM (mkS ``LIFT.ISem.Stmt.ret #[]))
  if ← isDefEq r (res (mkApp2 (mkConst ``LIFT.ISem.Outcome.illegal) ctx.C xl)) then
    return ← readEffects st (← liftM (mkS ``LIFT.ISem.Stmt.illegal #[]))
  if ← isDefEq r (res (mkApp2 (mkConst ``LIFT.ISem.Outcome.wait) ctx.C xl)) then
    return ← readEffects st (← liftM (mkS ``LIFT.ISem.Stmt.wait #[]))
  if let .inductInfo ind ← getConstInfo cfg.cause then
    for ctor in ind.ctors do
      if (← getConstInfoCtor ctor).numFields == 0 then
        let v ← mkFreshExprMVar (mkApp (mkConst ``BitVec) xl)
        if ← isDefEq r (res (mkApp4 (mkConst ``LIFT.ISem.Outcome.trap) ctx.C xl (mkConst ctor) v)) then
          return ← readEffects st (← liftM (mkS ``LIFT.ISem.Stmt.trap #[mkConst ctor, ← rE (← instantiateMVars v)]))
        let pc ← mkFreshExprMVar (mkApp (mkConst ``BitVec) xl)
        if ← isDefEq r (res (mkApp4 (mkConst ``LIFT.ISem.Outcome.trapAt) ctx.C xl (mkConst ctor) pc)) then
          return ← readEffects st (← liftM (mkS ``LIFT.ISem.Stmt.trapAt #[mkConst ctor, ← rE (← instantiateMVars pc)]))
  throwError "isem_read: unknown result:{indentExpr r}"

/-- The reading's simp set: the configuration's, with `readSimp` and without `readExclude`. -/
def ReadConfig.names (cfg : ReadConfig) : Array Name :=
  (cfg.simp ++ cfg.readSimp).filter (fun n => !cfg.readExclude.contains n)

/-- Read `body`, the second model's step on one instruction: `fields` its fields (bit vectors and Booleans),
`s0` the reference state the term's expressions read, `cur` the state the model runs on, `hyps` the
hypotheses. Returns the term and the sorts of its context. -/
def readBody (cfg : ReadConfig) (fields : Array Expr) (s0 cur : Expr) (hyps : Array Expr) (body : Expr) :
    MetaM (Expr × Array Expr) := do
  let mut tys : Array Expr := #[]
  for x in fields do
    let t ← inferType x
    if let some w ← bvWidth t then tys := tys.push (tyBv w)
    else if (← whnfR t).isConstOf ``Bool then tys := tys.push tyBool
    else throwError "isem_read: a field must be a bit vector or a Boolean: {x} : {t}"
  let names := cfg.names
  let hyps' ← hyps.mapM (simpHyp (cfg.hypUnfold ++ names))
  let inst ← hypInstances cfg.hypLemmas hyps'
  let base : Ctx := Ctx.mk cfg.toConfig (mkConst cfg.sig) (mkConst cfg.cause) (mkConst cfg.iface) s0 cur fields tys
  let t ← (readStmt body).run { base, rcfg := cfg, names, facts := hyps' ++ inst }
  let t ← instantiateMVars t
  if t.hasFVar then throwError "isem_read: the term still has free variables:{indentExpr t}"
  return (t, tys)

/-! ## The proof of a reading -/

/-- Split `g` on the fields `fs` (of a memory call's result) whose type is an inductive type with more than one
constructor (a write's fault, `Option`): the goals, one per combination. -/
partial def splitFields (g : MVarId) : List Expr → MetaM (List MVarId)
  | [] => return [g]
  | f :: rest => do
    if !f.isFVar then return ← splitFields g rest
    let fty ← g.withContext do whnfR (← inferType f)
    let several : Bool ← match fty.getAppFn with
      | .const n _ => do
        match (← getEnv).find? n with
        | some (.inductInfo ii) => pure (decide (ii.ctors.length > 1))
        | _ => pure false
      | _ => pure false
    if !several then return ← splitFields g rest
    let mut out := []
    for sg in ← g.cases f.fvarId! do
      out := out ++ (← splitFields sg.mvarId rest)
    return out

/-- The bridge's proof (`ISemBridge.lean`, `bridgeLoop`) for a reading: the same, and after a memory call is
case-split, the fields of its result that are themselves sums are split (a write through an interface returns
its fault as an `Option`). -/
partial def readBridgeLoop (cfg : BridgeConfig) (names : Array Name) (extra : Array Expr) (g : MVarId) :
    MetaM Unit := do
  let hyps ← propHyps g
  let ctx ← g.withContext <| mkBridgeCtx names extra hyps
  let simps := #[← Simp.getSimprocs]
  let (some g, _) ← g.withContext <| simpTarget g ctx simps | return
  if let some pr ← g.withContext do privBranch? cfg.toConfig (← instantiateMVars (← g.getType)) then
    if let some gs ← privCasesGoals cfg.toConfig g pr then
      for sg in gs do readBridgeLoop cfg names extra sg
      return
  if let some (s₁, s₂) ← splitIfTarget? g then
    readBridgeLoop cfg names extra s₁.mvarId
    readBridgeLoop cfg names extra s₂.mvarId
    return
  let tgt ← instantiateMVars (← g.getType)
  let call? := (findCall cfg.memRead tgt).orElse fun _ => findCall cfg.memWrite tgt
  if let some call := call? then
    let (fvs, g') ← g.generalize #[{ expr := call, xName? := `r }]
    for sg in ← g'.cases fvs[0]! do
      for gg in ← splitFields sg.mvarId sg.fields.toList do
        readBridgeLoop cfg names extra gg
    return
  try g.refl
  catch _ =>
    throwError "isem_read: the proof did not close:{indentD (MessageData.ofGoal g)}"

/-- `isem_read_bridge cfg`: `isem_bridge cfg` with `readBridgeLoop`, the proof `isem_read_table … prove` runs on
each reading. -/
syntax (name := isemReadBridge) "isem_read_bridge " ident : tactic

@[tactic isemReadBridge] def evalIsemReadBridge : Tactic.Tactic := fun stx => do
  let cfgName ← realizeGlobalConstNoOverloadWithInfo stx[1]
  let cfg ← unsafe evalConstCheck BridgeConfig ``BridgeConfig cfgName
  if !cfg.hypUnfold.isEmpty then
    let ids := cfg.hypUnfold.map mkIdent
    Tactic.evalTactic (← `(tactic| try simp only [$[$ids:ident],*] at *))
  let g ← Tactic.getMainGoal
  g.withContext do
    let terms ← stmtConsts (← instantiateMVars (← g.getType))
    let hyps ← propHyps g
    let extra ← hypInstances cfg.hypLemmas hyps
    readBridgeLoop cfg (proofNames cfg.toConfig terms) extra g
  Tactic.replaceMainGoal []

/-! ## Lean source of a term (for a generated module) -/

/-- Lean source of an `ISem` term: its `Stmt`, `Expr` and `Var` constructors in dot notation, the implicit
arguments of `Expr`'s constructors (widths and sorts) as named arguments so that the source elaborates to the
same term, every other argument (numbers, constants, causes) as Lean's printer writes it with full names. One
line per term. -/
partial def termSrc (e : Expr) : MetaM String := do
  let e ← instantiateMVars e
  let leaf (x : Expr) : MetaM String := do
    -- raw natural literals print as `nat_lit n` (a CSR number the reading builds), so that the source
    -- elaborates to the same term
    let f ← withOptions (fun o => ((o.setBool `pp.fullNames true).setBool `pp.natLit true).set `format.width (100000 : Nat))
      (ppExpr x)
    let txt := (toString f).replace "\n" " "
    return s!"({txt})"
  let some n := e.getAppFn.constName? | leaf e
  let isISem := n.getPrefix == ``LIFT.ISem.Stmt || n.getPrefix == ``LIFT.ISem.Expr || n.getPrefix == ``LIFT.ISem.Var
  let .ctorInfo ci ← getConstInfo n | leaf e
  unless isISem do return ← leaf e
  let args := e.getAppArgs
  forallTelescopeReducing ci.type fun xs _ => do
    let mut parts : Array String := #[s!".{n.getString!}"]
    for i in [ci.numParams:xs.size] do
      let some a := args[i]? | throwError "termSrc: partial application{indentExpr e}"
      let bi ← xs[i]!.fvarId!.getBinderInfo
      if bi.isExplicit then
        parts := parts.push (← termSrc a)
      else if n.getPrefix == ``LIFT.ISem.Expr then
        let nm := (← xs[i]!.fvarId!.getUserName).eraseMacroScopes
        parts := parts.push s!"({nm} := {← leaf a})"
    return if parts.size == 1 then parts[0]! else "(" ++ " ".intercalate parts.toList ++ ")"

/-! ## The table command -/

register_option isem.read.emit : String := {
  defValue := ""
  descr := "isem_read_table: write the source of the terms read to this file, and add no declaration" }

/-- `isem_read_table cfg ns [prove bcfg] : F where rows`, each row `| NAME (x₁ : T₁) … => instr`, with
`F = fun i b₁ … => body`: the second model's step `body` on the instruction `i`, over binders that are the
reference state the terms read (the type of `cfg.iface`'s state), the state the model runs on (the state of
`cfg.run`) and hypotheses. For each row the reading reads `body` on `instr` (`readBody`) and:
- with `set_option isem.read.emit "<file>"`: writes the term's source to the file (one declaration
  `isem_term sem_NAME : Stmt … := …` per row) and adds nothing;
- otherwise: checks that `ns.sem_NAME`, the term of the generated module, is the reading (the command fails
  and prints the source the reading gives when it is not); with `prove bcfg`, adds the theorem
  `<prefix>.NAME : ∀ x₁ … b₁ …, body = run ns.sem_NAME env s` in the current namespace, proved by the bridge's
  proof (`isem_read_bridge bcfg`; the kernel checks it). -/
syntax (name := isemReadTable) "isem_read_table " ident ident (" prove " ident ident)? " : " term " where"
  (ppLine isemRow)+ : command

@[command_elab isemReadTable] def elabIsemReadTable : CommandElab := fun stx => do
  let cfgId : Ident := ⟨stx[1]⟩
  let ns := stx[2].getId
  let prove? : Option (Ident × Name) :=
    if stx[3].isNone then none else some (⟨stx[3][1]⟩, stx[3][2].getId)
  let F : Term := ⟨stx[5]⟩
  let rows := stx[7].getArgs
  let cfgName ← liftCoreM <| realizeGlobalConstNoOverloadWithInfo cfgId
  let cfg ← liftTermElabM <| unsafe evalConstCheck ReadConfig ``ReadConfig cfgName
  let emitFile := isem.read.emit.get (← getOptions)
  let emit := !emitFile.isEmpty
  let mut src : Array String := #[]
  for row in rows do
    let name := row[1].getId.toString
    let fields : Array (Ident × Term) := row[2].getArgs.map fun fld => (⟨fld[1]⟩, ⟨fld[3]⟩)
    let instr : Term := ⟨row[4]⟩
    let binders ← fields.mapM fun (x, t) => `(Lean.Parser.Term.funBinder| ($x : $t))
    let fStx ← `(fun $binders* => $F $instr)
    let semName := ns ++ Name.mkSimple ("sem_" ++ name)
    let out ← liftTermElabM do
      let f ← elabTerm fStx none
      synthesizeSyntheticMVarsNoPostponing
      let f ← instantiateMVars f
      let f ← Meta.transform f (pre := fun e => return .continue e.headBeta)
      lambdaTelescope f fun xs body => do
        let flds := xs.extract 0 fields.size
        let rest := xs.extract fields.size xs.size
        let ifaceTy ← inferType (Lean.mkConst cfg.iface)
        let σ0 := ifaceTy.getArg! 2
        let σ ← forallTelescopeReducing (← inferType (Lean.mkConst cfg.run)) fun ys _ => inferType ys.back!
        let some s0 ← rest.findM? fun x => do isDefEq (← inferType x) σ0
          | throwError "isem_read_table: no binder of the reference state's type {σ0}"
        let some cur ← rest.findM? fun x => do isDefEq (← inferType x) σ
          | throwError "isem_read_table: no binder of the model's state type {σ}"
        let hyps ← rest.filterM fun x => do isProp (← inferType x)
        let (t, tys) ← readBody cfg flds s0 cur hyps body
        let gam := listExpr tys.toList
        let srcLine := s!"isem_term sem_{name} : LIFT.ISem.Stmt {cfg.sig} {cfg.cause} {← termSrc gam} :=\n  {← termSrc t}"
        if emit then return some srcLine
        let some ci := (← getEnv).find? semName
          | throwError "isem_read_table: {semName} does not exist; the reading gives:\n{srcLine}"
        let some v := ci.value? | throwError "isem_read_table: {semName} has no value"
        -- the same term, node for node; or, where the source's elaboration spells a sort through the
        -- signature (a variable bound by `rdcsr` or `xret` has the sort `.bv S.xlen` the constructor declares,
        -- the reading the sort of the model's value), definitionally the same
        unless v == t do
          unless ← isDefEq v t do
            throwError "isem_read_table: {semName} is not the reading of the model; the reading gives:\n{srcLine}"
          logInfo m!"isem_read_table: {semName} is the reading up to the spelling of a sort (definitionally equal)"
        if let some (bcfg, pre) := prove? then
          -- the theorem, by the bridge tactic, about the generated module's term
          let mut env := Lean.mkConst ``LIFT.ISem.Env.nil
          let mut restTys : List Expr := []
          for i in [:flds.size] do
            let j := flds.size - 1 - i
            env := mkApp4 (Lean.mkConst ``LIFT.ISem.Env.cons) tys[j]! (listExpr restTys) flds[j]! env
            restTys := tys[j]! :: restTys
          let rhs := mkAppN (Lean.mkConst cfg.run) #[gam, mkConst semName, env, cur]
          let stmt ← mkForallFVars xs (← mkEq body rhs)
          let thmName := (← getCurrNamespace) ++ pre ++ Name.mkSimple name
          let g ← withLCtx {} {} (mkFreshExprMVar stmt)
          let tac ← `(tactic| (intros; isem_read_bridge $bcfg))
          let gs ← Tactic.run g.mvarId! (Tactic.evalTactic tac)
          unless gs.isEmpty do throwError "isem_read_table: the proof of {name} left goals"
          let pf ← instantiateMVars g
          addDecl (.thmDecl { name := thmName, levelParams := [], type := stmt, value := pf, all := [thmName] })
        return none
    if let some l := out then src := src.push l
  if emit then
    IO.FS.writeFile emitFile ("\n\n".intercalate src.toList ++ "\n")
    logInfo m!"isem_read_table: {src.size} terms written to {emitFile}"

end LIFT.ISemReify
