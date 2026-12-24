/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the reifier, from a reference model's instruction to an `ISem` term and its proof

`isem_reify cfg name := fun (f₁ : BitVec w₁) … (s : σ) => body` reads one instruction of an ISA's
reference model (`body`, for example RISC-V's `RV32_Arch_Model.execute s (.ITYPE imm rs1 rd .ADDI)`) and adds
two declarations:
- `name : Stmt S C Γ`, the instruction's `ISem` term, where `Γ` lists the fields' sorts;
- `name.eq : ∀ f₁ … s, body = run name (Env.cons f₁ … Env.nil) s`, proved in the kernel.

`isem_table` (at the end) runs it on a list of instruction kinds and adds the table, the dispatch
`semOf` and its theorem.

The term and the proof are both made by the program. No term is written by hand.

**How the term is made (symbolic execution).**
1. `body` is simplified with the ISA's simp set (`Config.simp`): the model's helpers are unfolded,
   and the lemmas of `ISemOps.lean` (and the ISA's own) turn Sail's spellings into `ISem`'s
   operators.
2. A branch of the instruction (an `if` whose value is the model's result, not a bit vector) is
   split: each side is simplified again under its condition, and the two results are the two sides
   of `Stmt.ite`.
3. A memory read or write (`Config.memRead`, `Config.memWrite`) becomes `Stmt.load` or
   `Stmt.store`: the call is replaced by its success value (a new variable, or a new state) and
   the rest is read in turn. The fault case is the statement's own: a trap with the fault and the
   address.
4. What is left is a leaf: the result (retire, or a trap with a value and a cause; with
   `Config.toResult`, also illegal, wait, or a trap with no value) and the state as a chain of writes
   (`Config.regWrite`, `Config.pcWrite`) on the current state. The chain becomes `wreg` and `setpc`
   statements, in order.
6. The system part (milestone M4), when the configuration names it: a `match` on the privilege before
   the instruction (`Config.privRead`) becomes `ite`s on `Expr.priv`, one per privilege
   (`Config.privCases`), each side read under that privilege; a comparison of the privilege with one is
   `eq priv`; the model's CSR access check (`Config.csrCheck`) is `Expr.csrOK`; a CSR read at a computed
   number becomes `rdcsr` (the value a new variable), a CSR write `wrcsr`, and the model's return from a
   trap handler (`Config.xretCall`) `xret` (the pc a new variable).
5. Values become `Expr` nodes, operator by operator. A subterm with no free variable is a
   constant. A field or a loaded value is a variable. A read of the state before the instruction is
   `pc`, `npc`, `reg` or `csr`.

**How the proof is made.** Both sides are simplified with the same simp set, and with the
definitions of `ISem`'s meaning. Then, where a branch reads the privilege, the proof cases on it
first (`privCasesGoals`, through a proved disjunction); every `if` is split on (`splitIfTarget?`),
every memory call is case-split on its result, and each case closes by reflexivity. If the term were wrong, a case
would not close and the command would fail: the program is not trusted, Lean checks the proof.

The reifier knows nothing of RISC-V. An ISA gives it a `Config`: its widths, its cause type, its
interface and run function, its simp set, and the names of its state functions.
-/
import Lean
import LIFT.ISem
import LIFT.ISemOps

open Lean Meta Elab Command Term

namespace LIFT.ISemReify

initialize registerTraceClass `isem.reify

/-- What the reifier needs to know about an ISA's reference model. -/
structure Config where
  /-- the widths, a constant of type `Sig` -/
  sig : Name
  /-- the type of trap causes -/
  cause : Name
  /-- the model's instruction type -/
  instr : Name
  /-- the state's interface, a constant of type `Iface sig cause σ` -/
  iface : Name
  /-- `run : {Γ} → Stmt sig cause Γ → Env Γ → σ → R`, the right side of each theorem -/
  run : Name
  /-- definitions to unfold and lemmas to rewrite with, on the model's side -/
  simp : Array Name
  /-- more definitions to unfold in the proofs (the interface, the run function, its helpers) -/
  proofSimp : Array Name
  /-- register read `f s r` -/
  regRead : Name
  /-- register write `f s r v` -/
  regWrite : Name
  /-- next-pc write `f s v` -/
  pcWrite : Name
  /-- the CSR numbers the model's instructions may read -/
  csrs : Array Nat
  /-- memory read: the function, and the positions of the state, the address and the width -/
  memRead : Name
  memReadArgs : Nat × Nat × Nat
  /-- memory write: the function, and the positions of the state, address, width and data -/
  memWrite : Name
  memWriteArgs : Nat × Nat × Nat × Nat
  /-- the success constructor of the memory functions' result type -/
  resultOk : Name
  /-- the retire result, and the trap constructor (its value, then its cause) -/
  retire : Name
  trap : Name
  /-- the system part (milestone M4). The privilege read (a projection of the state) and the number
  `Iface.priv` gives each of its constructors: a `match` on the privilege before the instruction becomes
  `ite`s on `Expr.priv`, and the proofs case on the privilege. -/
  privRead : Name := .anonymous
  privCases : Array (Name × Nat) := #[]
  /-- the model's CSR access check, recognized against `Iface.csrOK` -/
  csrCheck : Name := .anonymous
  /-- the model's CSR read `f s csr` (a value) and its positions of the state and the number -/
  csrRead : Name := .anonymous
  csrReadArgs : Nat × Nat := (0, 1)
  /-- the model's CSR write `f s csr v` (a pair: a value the instruction ignores, and the new state) and
  its positions of the state, the number and the value -/
  csrWrite : Name := .anonymous
  csrWriteArgs : Nat × Nat × Nat := (0, 1, 2)
  /-- the model's return from a trap handler (a pair: the pc to resume at, and the new state),
  recognized against `Iface.xret`, and its position of the state -/
  xretCall : Name := .anonymous
  xretState : Nat := 0
  /-- the model's result of an `Outcome` (`toResult : Outcome cause xlen → result`): the leaves beyond
  retire and trap (`illegal`, `wait`, `trapAt`) are recognized through it -/
  toResult : Name := .anonymous
  deriving Inhabited

/-! ## Simplification -/

/-- A simp context from definitions (unfolded) and theorems (rewritten with), plus hypotheses. -/
def mkCtx (names : Array Name) (hyps : Array Expr := #[]) : MetaM Simp.Context := do
  let mut thms : SimpTheorems := {}
  for n in names do
    let info ← getConstInfo n
    if info matches .thmInfo _ then thms ← thms.addConst n
    else thms ← thms.addDeclToUnfold n
  for h in hyps do
    thms ← thms.add (.fvar h.fvarId!) #[] h
  Simp.mkContext (config := { maxSteps := 1000000 }) (simpTheorems := #[thms])
    (congrTheorems := ← getSimpCongrTheorems)

/-- Simplify `e` with `names` and the default simprocs (literal arithmetic, `if` on a literal). -/
def simpE (names : Array Name) (e : Expr) (hyps : Array Expr := #[]) : MetaM Expr := do
  let ctx ← mkCtx names hyps
  let (r, _) ← Simp.main e ctx (methods := Simp.mkDefaultMethodsCore #[← Simp.getSimprocs])
  instantiateMVars r.expr

/-! ## Finding branches and calls -/

/-- Does `t` (a type) hold plain values: bit vectors, Booleans, numbers, propositions? -/
def isValueType (t : Expr) : MetaM Bool := do
  let t ← whnfR t
  return t.isAppOf ``BitVec || t.isConstOf ``Bool || t.isConstOf ``Nat || t.isConstOf ``Int || t.isProp

/-- The first `if` (outside binders) whose result is not a plain value: a branch of the
instruction. Returns its condition. -/
partial def findStmtIte (e : Expr) : MetaM (Option Expr) := do
  if e.isAppOfArity ``ite 5 then
    let c := e.getArg! 1
    if !c.hasLooseBVars && !(← isValueType (e.getArg! 0)) then
      -- a branch inside the condition goes first
      if let some c' ← findStmtIte c then return some c'
      return some c
  match e with
  | .app f a => do
    if let some r ← findStmtIte f then return some r
    findStmtIte a
  | .mdata _ b => findStmtIte b
  | _ => return none

/-- The first application of `head` (outside binders, with no loose bound variable). -/
partial def findCall (head : Name) (e : Expr) : Option Expr :=
  if e.getAppFn.isConstOf head && !e.hasLooseBVars then some e
  else match e with
    | .app f a => (findCall head f).orElse fun _ => findCall head a
    | .mdata _ b => findCall head b
    | _ => none

/-- The first application of `head` that satisfies `p` (outside binders, with no loose bound variable). -/
partial def findCallWhere (head : Name) (p : Expr → Bool) (e : Expr) : Option Expr :=
  if e.getAppFn.isConstOf head && !e.hasLooseBVars && p e then some e
  else match e with
    | .app f a => (findCallWhere head p f).orElse fun _ => findCallWhere head p a
    | .mdata _ b => findCallWhere head p b
    | _ => none

/-- The first read of the privilege (`cfg.privRead x`) in a branch condition or a `match` discriminant
of `e` (outside binders and outside the model's CSR check, which reads it too): what the proofs case
on (`proveLoop`). -/
partial def privBranch? (cfg : Config) (e : Expr) : MetaM (Option Expr) := do
  if cfg.privRead.isAnonymous then return none
  let rec findRead (x : Expr) : Option Expr :=
    if !cfg.csrCheck.isAnonymous && x.getAppFn.isConstOf cfg.csrCheck then none
    else if x.isAppOfArity cfg.privRead 1 && !x.hasLooseBVars then some x
    else match x with
      | .app f a => (findRead f).orElse fun _ => findRead a
      | .mdata _ b => findRead b
      | _ => none
  let rec go (x : Expr) : MetaM (Option Expr) := do
    if x.isAppOfArity ``ite 5 || x.isAppOfArity ``dite 5 then
      if let some r := findRead (x.getArg! 1) then return some r
    if let some ma ← matchMatcherApp? x then
      for d in ma.discrs do
        if let some r := findRead d then return some r
    match x with
    | .app f a => if let some r ← go f then return some r else go a
    | .mdata _ b => go b
    | _ => return none
  go e

/-- Case on the privilege read `pr` in the goal `g`: one goal per constructor of `privCases`, each with
the hypothesis `pr = c`, which the proof's `simp` then rewrites with (the matches reduce, and so do the
term's tests of `Expr.priv`). Through a proved disjunction, not by generalizing `pr`: `simp` leaves an
`if`'s decision procedure stated on the condition before rewriting, which generalizing would make
ill-typed. `none` when the goal already has such a hypothesis (no second split). -/
def privCasesGoals (cfg : Config) (g : MVarId) (pr : Expr) : MetaM (Option (List MVarId)) := g.withContext do
  for h in (← getLCtx) do
    if let some (_, l, _) := h.type.eq? then
      if l == pr then return none
  let eqs ← cfg.privCases.toList.mapM fun (c, _) => mkEq pr (mkConst c)
  let some last := eqs.getLast? | return none
  let disj := (eqs.dropLast).foldr (fun a b => mkOr a b) last
  -- the disjunction, by cases on the privilege in a goal of its own
  let pf ← mkFreshExprMVar disj
  let (fvs, g1) ← pf.mvarId!.generalize #[{ expr := pr, xName? := `p }]
  for sg in ← g1.cases fvs[0]! do
    let ctx ← Simp.mkContext (simpTheorems := #[← (({} : SimpTheorems).addConst ``eq_self_iff_true >>=
      (·.addConst ``true_or) >>= (·.addConst ``or_true))])
    let (r, _) ← simpTarget sg.mvarId ctx #[← Simp.getSimprocs]
    if r.isSome then throwError "isem_reify: could not prove the privilege's cases"
  let g ← g.assert `hp disj (← instantiateMVars pf)
  let (h, g) ← g.intro1
  -- split the disjunction: `pr = c₁`, then `pr = c₂`, …
  let rec split (h : FVarId) (g : MVarId) (n : Nat) : MetaM (List MVarId) := do
    if n ≤ 1 then return [g]
    let gs ← g.cases h
    let some l := gs[0]? | throwError "isem_reify: privilege cases"
    let some r := gs[1]? | throwError "isem_reify: privilege cases"
    let some hl := l.fields[0]? | throwError "isem_reify: privilege cases"
    let some hr := r.fields[0]? | throwError "isem_reify: privilege cases"
    let _ := hl
    return l.mvarId :: (← split hr.fvarId! r.mvarId (n - 1))
  return some (← split h g eqs.length)

/-! ## Building terms -/

/-- What the reifier knows while it reads one instruction. -/
structure Ctx where
  cfg : Config
  /-- `S` and `C` as expressions -/
  S : Expr
  C : Expr
  /-- the interface -/
  I : Expr
  /-- the state before the instruction -/
  s0 : Expr
  /-- the current state (after the stores so far) -/
  cur : Expr
  /-- the variables of the context, front first, and their sorts -/
  vars : Array Expr
  tys : Array Expr

abbrev M := ReaderT Ctx MetaM

def tyBv (w : Expr) : Expr := mkApp (mkConst ``LIFT.ISem.Ty.bv) w
def tyBool : Expr := mkConst ``LIFT.ISem.Ty.bool

/-- A list of sorts as an expression. -/
def listExpr (tys : List Expr) : Expr :=
  tys.foldr (fun t l => mkApp3 (mkConst ``List.cons [0]) (mkConst ``LIFT.ISem.Ty) t l) (mkApp (mkConst ``List.nil [0]) (mkConst ``LIFT.ISem.Ty))

/-- The variable at position `i` of the context `tys`. -/
def mkVar : List Expr → Nat → MetaM Expr
  | t :: rest, 0 => return mkApp2 (mkConst ``LIFT.ISem.Var.here) (listExpr rest) t
  | u :: rest, i + 1 => do
    let x ← mkVar rest i
    return mkApp4 (mkConst ``LIFT.ISem.Var.there) (listExpr rest) (rest[i]!) u x
  | [], _ => throwError "isem_reify: no such variable"

def Γ : M Expr := do return listExpr (← read).tys.toList

/-- `@Expr.<c> S Γ args…` -/
def mkE (c : Name) (args : Array Expr) : M Expr := do
  let ctx ← read
  return mkAppN (mkConst c) (#[ctx.S, ← Γ] ++ args)

/-- `@Stmt.<c> S C Γ args…` -/
def mkS (c : Name) (args : Array Expr) : M Expr := do
  let ctx ← read
  return mkAppN (mkConst c) (#[ctx.S, ctx.C, ← Γ] ++ args)

/-- The width of a bit-vector type. -/
def bvWidth (t : Expr) : MetaM (Option Expr) := do
  let t ← whnfR t
  if t.isAppOfArity ``BitVec 1 then return some t.appArg! else return none

/-- Is `x` the privilege of the state before the instruction (`privRead s0`, or of a projection of it)? -/
def isPrivRead (ctx : Ctx) (x : Expr) : Bool :=
  !ctx.cfg.privRead.isAnonymous && x.isAppOfArity ctx.cfg.privRead 1 &&
    (let y := x.appArg!; y == ctx.s0 || (y.isApp && y.getAppNumArgs == 1 && y.appArg! == ctx.s0))

/-- The number `Iface.priv` gives the privilege constructor `b`, if `b` is one. -/
def privNum? (ctx : Ctx) (b : Expr) : Option Nat :=
  if b.isConst then (ctx.cfg.privCases.find? (·.1 == b.constName!)).map (·.2) else none

/-- `Expr.priv` compared with the number of a privilege. -/
def mkPrivEq (n : Nat) : M Expr := do
  let ctx ← read
  let xl := mkApp (mkConst ``LIFT.ISem.Sig.xlen) ctx.S
  let lit := mkApp2 (mkConst ``BitVec.ofNat) xl (mkRawNatLit n)
  mkE ``LIFT.ISem.Expr.eq #[xl, ← mkE ``LIFT.ISem.Expr.priv #[], ← mkE ``LIFT.ISem.Expr.const #[xl, lit]]

/-- `a` and `b` compared, when one is the privilege before the instruction and the other a privilege. -/
def privEq? (a b : Expr) : M (Option Expr) := do
  let ctx ← read
  if isPrivRead ctx a then if let some n := privNum? ctx b then return some (← mkPrivEq n)
  if isPrivRead ctx b then if let some n := privNum? ctx a then return some (← mkPrivEq n)
  return none

/-- The first `match` on the privilege before the instruction in `e` (outside binders): its
discriminant. -/
partial def findPrivMatch (e : Expr) : M (Option Expr) := do
  let ctx ← read
  if ctx.cfg.privRead.isAnonymous then return none
  if let some ma ← matchMatcherApp? e then
    for d in ma.discrs do
      if isPrivRead ctx d then return some d
  match e with
  | .app f a => if let some d ← findPrivMatch f then return some d else findPrivMatch a
  | .mdata _ b => findPrivMatch b
  | _ => return none

/-! ## Expressions -/

mutual

/-- An `ISem` expression whose value is `e` (a bit vector or a Boolean). -/
partial def reifyE (e : Expr) : M Expr := do
  let ctx ← read
  let e ← instantiateMVars e
  if e.isFVar then
    if let some i := ctx.vars.idxOf? e then
      return mkApp4 (mkConst ``LIFT.ISem.Expr.var) ctx.S (← Γ) ctx.tys[i]! (← mkVar ctx.tys.toList i)
  let ty ← inferType e
  let w? ← bvWidth ty
  let isBool := (← whnfR ty).isConstOf ``Bool
  -- a constant
  if !e.hasFVar then
    if let some w := w? then return ← mkE ``LIFT.ISem.Expr.const #[w, e]
    if isBool then return ← mkE ``LIFT.ISem.Expr.bconst #[e]
  let args := e.getAppArgs
  let bin (c : Name) : M Expr := do
    let some w := w? | throwError "isem_reify: not a bit vector: {e}"
    mkE c #[w, ← reifyE args[args.size - 2]!, ← reifyE args[args.size - 1]!]
  let cmp (c : Name) (a b : Expr) : M Expr := do
    let some w ← bvWidth (← inferType a) | throwError "isem_reify: not a bit vector: {a}"
    mkE c #[w, ← reifyE a, ← reifyE b]
  match e.getAppFn.constName?, args.size with
  | some ``HAdd.hAdd, 6 => bin ``LIFT.ISem.Expr.add
  | some ``HSub.hSub, 6 => bin ``LIFT.ISem.Expr.sub
  | some ``HMul.hMul, 6 => bin ``LIFT.ISem.Expr.mul
  | some ``HAnd.hAnd, 6 => if isBool then failE e else bin ``LIFT.ISem.Expr.and
  | some ``HOr.hOr, 6 => if isBool then failE e else bin ``LIFT.ISem.Expr.or
  | some ``HXor.hXor, 6 => if isBool then failE e else bin ``LIFT.ISem.Expr.xor
  | some ``HDiv.hDiv, 6 => bin ``LIFT.ISem.Expr.udiv
  | some ``HMod.hMod, 6 => bin ``LIFT.ISem.Expr.urem
  | some ``BitVec.sdiv, 3 => bin ``LIFT.ISem.Expr.sdiv
  | some ``BitVec.srem, 3 => bin ``LIFT.ISem.Expr.srem
  | some ``LIFT.ISem.mulhss, 3 => bin ``LIFT.ISem.Expr.mulhss
  | some ``LIFT.ISem.mulhsu, 3 => bin ``LIFT.ISem.Expr.mulhsu
  | some ``LIFT.ISem.mulhuu, 3 => bin ``LIFT.ISem.Expr.mulhuu
  | some ``Complement.complement, 3 => do
    let some w := w? | failE e
    mkE ``LIFT.ISem.Expr.not #[w, ← reifyE args[2]!]
  | some ``HShiftLeft.hShiftLeft, 6 | some ``HShiftRight.hShiftRight, 6 => do
    let some w := w? | failE e
    let some v ← bvWidth (← inferType args[5]!) | failE e
    let c := if e.isAppOf ``HShiftLeft.hShiftLeft then ``LIFT.ISem.Expr.shl else ``LIFT.ISem.Expr.lshr
    mkE c #[w, v, ← reifyE args[4]!, ← reifyE args[5]!]
  | some ``BitVec.sshiftRight, 3 => do
    let some w := w? | failE e
    let amt := args[2]!
    unless amt.isAppOfArity ``BitVec.toNat 2 do failE e
    mkE ``LIFT.ISem.Expr.ashr #[w, amt.getArg! 0, ← reifyE args[1]!, ← reifyE (amt.getArg! 1)]
  | some ``BitVec.setWidth, 3 => mkE ``LIFT.ISem.Expr.zext #[args[0]!, args[1]!, ← reifyE args[2]!]
  | some ``BitVec.signExtend, 3 => mkE ``LIFT.ISem.Expr.sext #[args[0]!, args[1]!, ← reifyE args[2]!]
  | some ``BitVec.extractLsb', 4 => mkE ``LIFT.ISem.Expr.extract #[args[0]!, args[1]!, args[2]!, ← reifyE args[3]!]
  | some ``HAppend.hAppend, 6 => do
    let some w ← bvWidth (← inferType args[4]!) | failE e
    let some v ← bvWidth (← inferType args[5]!) | failE e
    mkE ``LIFT.ISem.Expr.concat #[w, v, ← reifyE args[4]!, ← reifyE args[5]!]
  | some ``BitVec.ofBool, 1 => mkE ``LIFT.ISem.Expr.ofBool #[← reifyE args[0]!]
  | some ``BEq.beq, 4 => do
    if let some p ← privEq? args[2]! args[3]! then return p
    cmp ``LIFT.ISem.Expr.eq args[2]! args[3]!
  | some ``BitVec.ult, 3 => cmp ``LIFT.ISem.Expr.ult args[1]! args[2]!
  | some ``BitVec.slt, 3 => cmp ``LIFT.ISem.Expr.slt args[1]! args[2]!
  | some ``BitVec.getLsbD, 3 => do
    if args[2]!.hasFVar then failE e
    mkE ``LIFT.ISem.Expr.bit #[args[0]!, args[2]!, ← reifyE args[1]!]
  | some ``and, 2 => mkE ``LIFT.ISem.Expr.band #[← reifyE args[0]!, ← reifyE args[1]!]
  | some ``or, 2 => mkE ``LIFT.ISem.Expr.bor #[← reifyE args[0]!, ← reifyE args[1]!]
  | some ``not, 1 => mkE ``LIFT.ISem.Expr.bnot #[← reifyE args[0]!]
  | some ``ite, 5 => do
    let t ← if let some w := w? then pure (tyBv w) else if isBool then pure tyBool else failE e
    mkE ``LIFT.ISem.Expr.ite #[t, ← reifyP args[1]!, ← reifyE args[3]!, ← reifyE args[4]!]
  | _, _ => do
    if isBool && !ctx.cfg.csrCheck.isAnonymous && e.getAppFn.isConstOf ctx.cfg.csrCheck then
      return ← reifyCsrOK e
    reifyLeaf e w?

/-- The model's CSR access check on the state before the instruction, as `Expr.csrOK`: recognized by
unifying it with `Iface.csrOK s0 ?c ?w`. -/
partial def reifyCsrOK (e : Expr) : M Expr := do
  let ctx ← read
  let σ ← inferType ctx.s0
  let cw := mkApp (mkConst ``LIFT.ISem.Sig.cw) ctx.S
  let c ← mkFreshExprMVar (mkApp (mkConst ``BitVec) cw)
  let w ← mkFreshExprMVar (mkConst ``Bool)
  let pat := mkAppN (mkConst ``LIFT.ISem.Iface.csrOK) #[ctx.S, ctx.C, σ, ctx.I, ctx.s0, c, w]
  unless ← isDefEq e pat do failE e
  mkE ``LIFT.ISem.Expr.csrOK #[← reifyE (← instantiateMVars c), ← reifyE (← instantiateMVars w)]

/-- A read of the state before the instruction. -/
partial def reifyLeaf (e : Expr) (w? : Option Expr) : M Expr := do
  let ctx ← read
  -- a register
  if e.isAppOfArity ctx.cfg.regRead 2 && e.getArg! 0 == ctx.s0 then
    return ← mkE ``LIFT.ISem.Expr.reg #[← reifyE (e.getArg! 1)]
  if w?.isNone then failE e
  -- the pc, the fall-through pc, a CSR: compared by unfolding the interface
  let σ ← inferType ctx.s0
  let ifaceApp (field : Name) : Expr := mkAppN (mkConst field) #[ctx.S, ctx.C, σ, ctx.I, ctx.s0]
  if ← withNewMCtxDepth (isDefEq e (ifaceApp ``LIFT.ISem.Iface.pc)) then return ← mkE ``LIFT.ISem.Expr.pc #[]
  if ← withNewMCtxDepth (isDefEq e (ifaceApp ``LIFT.ISem.Iface.npc)) then return ← mkE ``LIFT.ISem.Expr.npc #[]
  for c in ctx.cfg.csrs do
    let cw := mkApp (mkConst ``LIFT.ISem.Sig.cw) ctx.S
    let num := mkApp2 (mkConst ``BitVec.ofNat) cw (mkRawNatLit c)
    let rd := mkApp (ifaceApp ``LIFT.ISem.Iface.rdCsr) num
    if ← withNewMCtxDepth (isDefEq e rd) then return ← mkE ``LIFT.ISem.Expr.csr #[num]
  failE e

/-- An `ISem` Boolean whose meaning is the proposition `p` (the condition of an `if`). -/
partial def reifyP (p : Expr) : M Expr := do
  let p ← instantiateMVars p
  match p.getAppFn.constName?, p.getAppArgs with
  | some ``Eq, #[t, a, b] =>
    if t.isConstOf ``Bool && b.isConstOf ``Bool.true then reifyE a
    else if t.isConstOf ``Bool && b.isConstOf ``Bool.false then mkE ``LIFT.ISem.Expr.bnot #[← reifyE a]
    else do
      if let some q ← privEq? a b then return q
      let some w ← bvWidth t | failE p
      mkE ``LIFT.ISem.Expr.eq #[w, ← reifyE a, ← reifyE b]
  | some ``Not, #[q] => mkE ``LIFT.ISem.Expr.bnot #[← reifyP q]
  | some ``And, #[q, r] => mkE ``LIFT.ISem.Expr.band #[← reifyP q, ← reifyP r]
  | some ``Or, #[q, r] => mkE ``LIFT.ISem.Expr.bor #[← reifyP q, ← reifyP r]
  | some ``True, #[] => mkE ``LIFT.ISem.Expr.bconst #[mkConst ``Bool.true]
  | some ``False, #[] => mkE ``LIFT.ISem.Expr.bconst #[mkConst ``Bool.false]
  | _, _ => failE p

partial def failE {α : Type} (e : Expr) : M α := throwError "isem_reify: no ISem form for{indentExpr e}"

end

/-! ## Statements -/

/-- The effects of the state `st`, a chain of writes on the current state, then `k`. -/
partial def effects (st k : Expr) : M Expr := do
  let ctx ← read
  if st == ctx.cur then return k
  let args := st.getAppArgs
  if st.isAppOfArity ctx.cfg.regWrite 3 then
    effects args[0]! (← mkS ``LIFT.ISem.Stmt.wreg #[← reifyE args[1]!, ← reifyE args[2]!, k])
  else if st.isAppOfArity ctx.cfg.pcWrite 2 then
    effects args[0]! (← mkS ``LIFT.ISem.Stmt.setpc #[← reifyE args[1]!, k])
  else throwError "isem_reify: not a chain of writes on the current state:{indentExpr st}"

/-- The address of a memory call: the virtual address, without the widening to the physical
width. -/
def unwrapAddr (a : Expr) : Expr :=
  if a.isAppOfArity ``BitVec.setWidth 3 then a.getArg! 2 else a

/-- The `ISem` statement of the model's result `e`. -/
partial def symExec (e : Expr) (depth : Nat := 0) : M Expr := do
  let ctx ← read
  let cfg := ctx.cfg
  if depth > 64 then throwError "isem_reify: more than 64 nested branches and calls; a condition does not simplify"
  let symExec (e : Expr) : M Expr := symExec e (depth + 1)
  let e ← simpE cfg.simp e
  trace[isem.reify] "symExec{indentExpr e}"
  -- a `match` on the privilege: one branch per privilege (`privCases`), the last one the final `else`
  if let some d ← findPrivMatch e then
    trace[isem.reify] "privilege split on{indentExpr d}"
    let mut branches : Array Expr := #[]
    for (ctor, _) in cfg.privCases do
      let eq ← mkEq d (mkConst ctor)
      let ek ← withLocalDeclD `h eq fun h => simpE cfg.simp e #[h]
      branches := branches.push (← symExec ek)
    let some last := branches.back? | throwError "isem_reify: no privilege cases in the configuration"
    let mut t := last
    for i in (List.range (cfg.privCases.size - 1)).reverse do
      t ← mkS ``LIFT.ISem.Stmt.ite #[← mkPrivEq cfg.privCases[i]!.2, branches[i]!, t]
    return t
  -- a branch
  if let some c ← findStmtIte e then
    trace[isem.reify] "branch on{indentExpr c}"
    let cI ← reifyP c
    trace[isem.reify] "condition reified"
    let eT ← withLocalDeclD `h c fun h => simpE cfg.simp e #[h]
    let eF ← withLocalDeclD `h (mkNot c) fun h => simpE cfg.simp e #[h]
    return ← mkS ``LIFT.ISem.Stmt.ite #[cI, ← symExec eT, ← symExec eF]
  -- a memory read
  if let some call := findCall cfg.memRead e then
    let args := call.getAppArgs
    let (si, ai, ni) := cfg.memReadArgs
    unless args[si]! == ctx.cur do throwError "isem_reify: a read of another state:{indentExpr call}"
    let n := args[ni]!
    let a := unwrapAddr args[ai]!
    let rty ← whnfR (← inferType call)
    let w8n := mkNatMul (mkNatLit 8) n
    let aI ← reifyE a
    return ← withLocalDeclD `v (mkApp (mkConst ``BitVec) w8n) fun v => do
      let ok := mkAppN (mkConst cfg.resultOk rty.getAppFn.constLevels!) (rty.getAppArgs.push v)
      let e' := e.replace fun x => if x == call then some ok else none
      let k ← withReader (fun c => { c with vars := #[v] ++ c.vars, tys := #[tyBv w8n] ++ c.tys }) (symExec e')
      mkS ``LIFT.ISem.Stmt.load #[n, aI, k]
  -- a memory write
  if let some call := findCall cfg.memWrite e then
    let args := call.getAppArgs
    let (si, ai, ni, di) := cfg.memWriteArgs
    unless args[si]! == ctx.cur do throwError "isem_reify: a write to another state:{indentExpr call}"
    let n := args[ni]!
    let aI ← reifyE (unwrapAddr args[ai]!)
    let dI ← reifyE args[di]!
    let pty ← whnfR (← inferType call)
    let rty := pty.getArg! 0
    let sty := pty.getArg! 1
    return ← withLocalDeclD `b (mkConst ``Bool) fun b => withLocalDeclD `s sty fun s' => do
      let ok := mkAppN (mkConst cfg.resultOk rty.getAppFn.constLevels!) (rty.getAppArgs.push b)
      let pair := mkAppN (mkConst ``Prod.mk pty.getAppFn.constLevels!) #[rty, sty, ok, s']
      let e' := e.replace fun x => if x == call then some pair else none
      let k ← withReader (fun c => { c with cur := s' }) (symExec e')
      mkS ``LIFT.ISem.Stmt.store #[n, aI, dI, k]
  -- a CSR read at a computed number (a literal one is an expression, `reifyLeaf`): the model's read is
  -- a pure value; it becomes `rdcsr` and the rest sees it as a new variable
  if !cfg.csrRead.isAnonymous then
    let (si, ni) := cfg.csrReadArgs
    if let some call := findCallWhere cfg.csrRead (fun c => (c.getArg! ni).hasFVar) e then
      let args := call.getAppArgs
      unless args[si]! == ctx.cur do throwError "isem_reify: a CSR read of another state:{indentExpr call}"
      let cI ← reifyE args[ni]!
      let vty ← inferType call
      let some w ← bvWidth vty | throwError "isem_reify: a CSR read that is not a bit vector:{indentExpr call}"
      return ← withLocalDeclD `v vty fun v => do
        let e' := e.replace fun x => if x == call then some v else none
        let k ← withReader (fun c => { c with vars := #[v] ++ c.vars, tys := #[tyBv w] ++ c.tys }) (symExec e')
        mkS ``LIFT.ISem.Stmt.rdcsr #[cI, k]
  -- a CSR write: the model returns a value (unused) and the new state; it becomes `wrcsr`
  if !cfg.csrWrite.isAnonymous then
    if let some call := findCall cfg.csrWrite e then
      let args := call.getAppArgs
      let (si, ni, vi) := cfg.csrWriteArgs
      unless args[si]! == ctx.cur do throwError "isem_reify: a CSR write to another state:{indentExpr call}"
      let cI ← reifyE args[ni]!
      let vI ← reifyE args[vi]!
      let pty ← whnfR (← inferType call)
      unless pty.isAppOfArity ``Prod 2 do throwError "isem_reify: a CSR write that is not a pair:{indentExpr call}"
      return ← withLocalDeclD `b (pty.getArg! 0) fun b => withLocalDeclD `s (pty.getArg! 1) fun s' => do
        let pair := mkAppN (mkConst ``Prod.mk pty.getAppFn.constLevels!) #[pty.getArg! 0, pty.getArg! 1, b, s']
        let e' := e.replace fun x => if x == call then some pair else none
        -- the value is not a variable of the context: if the rest used it, reading it fails
        let k ← withReader (fun c => { c with cur := s' }) (symExec e')
        mkS ``LIFT.ISem.Stmt.wrcsr #[cI, vI, k]
  -- the return from a trap handler: the model returns the pc to resume at and the new state; it becomes
  -- `xret` and the rest sees the pc as a new variable
  if !cfg.xretCall.isAnonymous then
    if let some call := findCall cfg.xretCall e then
      unless call.getAppArgs[cfg.xretState]! == ctx.cur do
        throwError "isem_reify: a trap return from another state:{indentExpr call}"
      let σ ← inferType ctx.s0
      unless ← isDefEq call (mkAppN (mkConst ``LIFT.ISem.Iface.xret) #[ctx.S, ctx.C, σ, ctx.I, ctx.cur]) do
        throwError "isem_reify: not the interface's trap return:{indentExpr call}"
      let pty ← whnfR (← inferType call)
      unless pty.isAppOfArity ``Prod 2 do throwError "isem_reify: a trap return that is not a pair:{indentExpr call}"
      let some w ← bvWidth (pty.getArg! 0) | throwError "isem_reify: a trap return whose pc is not a bit vector"
      return ← withLocalDeclD `v (pty.getArg! 0) fun v => withLocalDeclD `s (pty.getArg! 1) fun s' => do
        let pair := mkAppN (mkConst ``Prod.mk pty.getAppFn.constLevels!) #[pty.getArg! 0, pty.getArg! 1, v, s']
        let e' := e.replace fun x => if x == call then some pair else none
        let k ← withReader (fun c => { c with cur := s', vars := #[v] ++ c.vars, tys := #[tyBv w] ++ c.tys })
          (symExec e')
        mkS ``LIFT.ISem.Stmt.xret #[k]
  -- a leaf: the result and the state
  unless e.isAppOfArity ``Prod.mk 4 do throwError "isem_reify: not a result:{indentExpr e}"
  let r := e.getArg! 2
  let st := e.getArg! 3
  if r.isConstOf cfg.retire then return ← effects st (← mkS ``LIFT.ISem.Stmt.ret #[])
  if r.isAppOfArity cfg.trap 2 then
    return ← effects st (← mkS ``LIFT.ISem.Stmt.trap #[r.getArg! 1, ← reifyE (r.getArg! 0)])
  -- the system part's outcomes, recognized through the model's result of an outcome
  if !cfg.toResult.isAnonymous then
    let xl := mkApp (mkConst ``LIFT.ISem.Sig.xlen) ctx.S
    let res (o : Expr) : Expr := mkApp (mkConst cfg.toResult) o
    if ← isDefEq r (res (mkApp2 (mkConst ``LIFT.ISem.Outcome.illegal) ctx.C xl)) then
      return ← effects st (← mkS ``LIFT.ISem.Stmt.illegal #[])
    if ← isDefEq r (res (mkApp2 (mkConst ``LIFT.ISem.Outcome.wait) ctx.C xl)) then
      return ← effects st (← mkS ``LIFT.ISem.Stmt.wait #[])
    -- a trap with no value: each cause (a constructor of the cause type with no field) in turn
    if let .inductInfo ind ← getConstInfo cfg.cause then
      for ctor in ind.ctors do
        if (← getConstInfoCtor ctor).numFields == 0 then
          let pc ← mkFreshExprMVar (mkApp (mkConst ``BitVec) xl)
          if ← isDefEq r (res (mkApp4 (mkConst ``LIFT.ISem.Outcome.trapAt) ctx.C xl (mkConst ctor) pc)) then
            return ← effects st (← mkS ``LIFT.ISem.Stmt.trapAt #[mkConst ctor, ← reifyE (← instantiateMVars pc)])
  throwError "isem_reify: unknown result:{indentExpr r}"

/-! ## The proof -/

/-- Close `g`: split every `if`, case-split every memory call, close each case by reflexivity. -/
partial def proveLoop (cfg : Config) (names : Array Name) (g : MVarId) : MetaM Unit := do
  -- the conditions split on so far rewrite every copy of themselves
  let hyps ← g.withContext do
    (← getLCtx).getFVars.filterM fun x => do isProp (← inferType x)
  let ctx ← g.withContext <| mkCtx names hyps
  let simps := #[← Simp.getSimprocs]
  let (some g, _) ← g.withContext <| simpTarget g ctx simps | return
  -- a branch on the privilege: case on the privilege first, so that both sides reduce
  if let some pr ← g.withContext do privBranch? cfg (← instantiateMVars (← g.getType)) then
    if let some gs ← privCasesGoals cfg g pr then
      trace[isem.reify] "proof: cases on{indentExpr pr}"
      for sg in gs do proveLoop cfg names sg
      return
  if let some (s₁, s₂) ← splitIfTarget? g then
    proveLoop cfg names s₁.mvarId
    proveLoop cfg names s₂.mvarId
    return
  let tgt ← instantiateMVars (← g.getType)
  trace[isem.reify] "proof goal{indentExpr tgt}"
  let call? := (findCall cfg.memRead tgt).orElse fun _ => findCall cfg.memWrite tgt
  if let some call := call? then
    let (fvs, g') ← g.generalize #[{ expr := call, xName? := `r }]
    let isWrite := call.getAppFn.isConstOf cfg.memWrite
    let gs ← g'.cases fvs[0]!
    for sg in gs do
      if isWrite then
        -- the pair: case-split its result too
        let some rf := sg.fields[0]? | throwError "isem_reify: unexpected pair"
        let gs2 ← sg.mvarId.cases rf.fvarId!
        for sg2 in gs2 do proveLoop cfg names sg2.mvarId
      else proveLoop cfg names sg.mvarId
    return
  try g.refl
  catch _ => throwError "isem_reify: the proof did not close:{indentD (MessageData.ofGoal g)}"

/-- The names the proof unfolds: the model's simp set, the proof's, the term and `ISem`'s meaning. -/
def proofNames (cfg : Config) (terms : Array Name) : Array Name :=
  cfg.simp ++ cfg.proofSimp ++ terms ++ #[cfg.run, ``LIFT.ISem.Stmt.run, ``LIFT.ISem.Stmt.exec,
    ``LIFT.ISem.Expr.eval, ``LIFT.ISem.Env.get_cons_here, ``LIFT.ISem.Env.get_cons_there]

/-- `isem_prove cfg [t₁, …]` proves `model = run t env s` the way `isem_reify` does, unfolding the
terms `tᵢ`. Used by the tests' control: it must fail on a wrong term. -/
syntax (name := isemProve) "isem_prove " ident " [" ident,* "]" : tactic

@[tactic isemProve] def evalIsemProve : Tactic.Tactic := fun stx => do
  let cfgName ← realizeGlobalConstNoOverloadWithInfo stx[1]
  let cfg ← unsafe evalConstCheck Config ``Config cfgName
  let terms ← stx[3].getSepArgs.mapM fun t => realizeGlobalConstNoOverloadWithInfo t
  let g ← Tactic.getMainGoal
  let (_, g) ← g.intros
  proveLoop cfg (proofNames cfg terms) g
  Tactic.replaceMainGoal []

/-! ## The command -/

/-- `isem_reify cfg name := fun (fields…) (s : σ) => body`: add `name`, the `ISem` term of
`body`, and `name_eq`, its proof (module header). -/
syntax (name := isemReify) "isem_reify " ident ident " := " term : command

@[command_elab isemReify] def elabIsemReify : CommandElab := fun stx => do
  let cfgName ← liftCoreM <| realizeGlobalConstNoOverloadWithInfo stx[1]
  let declName := (← getCurrNamespace) ++ stx[2].getId
  liftTermElabM do
    let cfg ← unsafe evalConstCheck Config ``Config cfgName
    let f ← elabTerm stx[4] none
    synthesizeSyntheticMVarsNoPostponing
    let f ← instantiateMVars f
    lambdaTelescope f fun xs body => do
      let fields := xs.pop
      let s := xs.back!
      let mut tys : Array Expr := #[]
      for x in fields do
        let t ← inferType x
        if let some w ← bvWidth t then tys := tys.push (tyBv w)
        else if (← whnfR t).isConstOf ``Bool then tys := tys.push tyBool
        else throwError "isem_reify: a field must be a bit vector or a Boolean: {x} : {t}"
      let S := Lean.mkConst cfg.sig
      let C := Lean.mkConst cfg.cause
      let I := Lean.mkConst cfg.iface
      let ctx : Ctx := { cfg, S, C, I, s0 := s, cur := s, vars := fields, tys }
      let t ← (symExec body).run ctx
      let t ← instantiateMVars t
      if t.hasFVar then throwError "isem_reify: the term still has free variables:{indentExpr t}"
      let gam := listExpr tys.toList
      let ty := mkApp3 (Lean.mkConst ``LIFT.ISem.Stmt) S C gam
      addDecl (.defnDecl (mkDefinitionValEx declName [] ty t .abbrev .safe [declName]))
      compileDecls #[declName]
      enableRealizationsForConst declName
      -- the environment of the fields, and the theorem
      let mut env := Lean.mkConst ``LIFT.ISem.Env.nil
      let mut rest : List Expr := []
      for i in [:fields.size] do
        let j := fields.size - 1 - i
        let l := listExpr rest
        env := mkApp4 (Lean.mkConst ``LIFT.ISem.Env.cons) tys[j]! l fields[j]! env
        rest := tys[j]! :: rest
      let rhs := mkAppN (Lean.mkConst cfg.run) #[gam, Lean.mkConst declName, env, s]
      let stmt ← mkForallFVars xs (← mkEq body rhs)
      let g ← mkFreshExprMVar stmt
      let (_, g') ← g.mvarId!.introN xs.size
      proveLoop cfg (proofNames cfg #[declName]) g'
      let pf ← instantiateMVars g
      let thmName := declName ++ `eq
      addDecl (.thmDecl { name := thmName, levelParams := [], type := stmt, value := pf, all := [thmName] })

/-! ## Tables -/

syntax isemField := "(" ident " : " term ")"
syntax isemRow := "| " ident isemField* " => " term

/-- `isem_table cfg table semOf : f where rows`, each row `| NAME (x₁ : T₁) … => instr`: for each row,
`isem_reify cfg sem_NAME := fun x₁ … s => f s instr`; then
- `table : Array (Entry f run)`, one certified row per instruction kind (its proof is
  `sem_NAME.eq`);
- `semOf : I → Option (Inst S C)`, the term and the fields of an instruction, `none` outside the
  table;
- `semOf.sound : semOf i = some s → f m i = run s.t s.env m`. -/
syntax (name := isemTable) "isem_table " ident ident ident " : " term " where" (ppLine isemRow)+ : command

@[command_elab isemTable] def elabIsemTable : CommandElab := fun stx => do
  let cfgId : Ident := ⟨stx[1]⟩
  let tableId : Ident := ⟨stx[2]⟩
  let semOfId : Ident := ⟨stx[3]⟩
  let f : Term := ⟨stx[5]⟩
  let rows := stx[7].getArgs
  let cfgName ← liftCoreM <| realizeGlobalConstNoOverloadWithInfo cfgId
  let cfg ← liftTermElabM <| unsafe evalConstCheck Config ``Config cfgName
  let S := mkCIdent cfg.sig
  let C := mkCIdent cfg.cause
  let I := mkCIdent cfg.instr
  let run := mkCIdent cfg.run
  let mut entries : Array Term := #[]
  -- `semOf`'s alternatives: the rows with no field first (the match compiler's splitter, which `split`
  -- uses on `semOf`, is slow on a field-less pattern after many others: over 100 s for one), then the
  -- others, each group in the table's order. The table (`archTable`) keeps the rows' order.
  let mut altsNoField : Array (TSyntax ``Lean.Parser.Term.matchAlt) := #[]
  let mut alts : Array (TSyntax ``Lean.Parser.Term.matchAlt) := #[]
  let mut eqs : Array Ident := #[]
  for row in rows do
    let name := row[1].getId.toString
    let fields : Array (Ident × Term) := row[2].getArgs.map fun fld => (⟨fld[1]⟩, ⟨fld[3]⟩)
    let instr : Term := ⟨row[4]⟩
    let semId := mkIdent (Name.mkSimple ("sem_" ++ name))
    let eqId := mkIdent (Name.mkStr (Name.mkSimple ("sem_" ++ name)) "eq")
    eqs := eqs.push eqId
    let binders ← fields.mapM fun (x, t) => `(Lean.Parser.Term.funBinder| ($x : $t))
    elabCommand (← `(isem_reify $cfgId $semId := fun $binders* s => $f s $instr))
    let envT ← fields.foldrM (fun (x, _) acc => `(LIFT.ISem.Env.cons $x $acc)) (← `(LIFT.ISem.Env.nil))
    let xs := fields.map (·.1)
    let instrFn ← `(fun (env : LIFT.ISem.Env (LIFT.ISem.Stmt.ctx $semId)) => (match env with | $envT => $instr))
    let soundFn ← `(fun (env : LIFT.ISem.Env (LIFT.ISem.Stmt.ctx $semId)) s => (match env with | $envT => $eqId $xs* s))
    let nameLit : Term := quote name
    let entry ← `(LIFT.ISem.Entry.mk $nameLit (LIFT.ISem.Stmt.ctx $semId) $semId $instrFn $soundFn)
    entries := entries.push entry
    let alt ← `(Lean.Parser.Term.matchAltExpr| | $instr => some ⟨_, $semId, $envT⟩)
    if fields.isEmpty then altsNoField := altsNoField.push alt else alts := alts.push alt
  alts := altsNoField ++ alts
  elabCommand (← `(def $tableId : Array (LIFT.ISem.Entry $f $run) := #[$entries,*]))
  elabCommand (← `(def $semOfId (i : $I) : Option (LIFT.ISem.Inst $S $C) :=
    match i with
    $alts:matchAlt*
    | _ => none))
  let soundId := mkIdent (semOfId.getId ++ `sound)
  elabCommand (← `(theorem $soundId {i : $I} {x : LIFT.ISem.Inst $S $C} (h : $semOfId i = some x) (s) :
      $f s i = $run x.t x.env s := by
    unfold $semOfId:ident at h
    split at h
    all_goals first
      | (cases h; simp only [$[$eqs:ident],*])
      | contradiction))

end LIFT.ISemReify
