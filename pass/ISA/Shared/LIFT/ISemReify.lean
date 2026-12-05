/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the reifier, from a reference model's instruction to an `ISem` term and its proof

`isem_reify cfg name := fun (f₁ : BitVec w₁) … (s : σ) => body` reads one instruction of an ISA's
reference model (`body`, for example RISC-V's `Arch.execute s (.ITYPE imm rs1 rd .ADDI)`) and adds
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
4. What is left is a leaf: the result (retire, or a trap with a value and a cause) and the state as
   a chain of writes (`Config.regWrite`, `Config.pcWrite`) on the current state. The chain becomes
   `wreg` and `setpc` statements, in order.
5. Values become `Expr` nodes, operator by operator. A subterm with no free variable is a
   constant. A field or a loaded value is a variable. A read of the state before the instruction is
   `pc`, `npc`, `reg` or `csr`.

**How the proof is made.** Both sides are simplified with the same simp set, and with the
definitions of `ISem`'s meaning. Then every `if` is split on (`splitIfTarget?`), every memory call
is case-split on its result, and each case closes by reflexivity. If the term were wrong, a case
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
  | some ``BEq.beq, 4 => cmp ``LIFT.ISem.Expr.eq args[2]! args[3]!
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
  | _, _ => reifyLeaf e w?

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
  -- a leaf: the result and the state
  unless e.isAppOfArity ``Prod.mk 4 do throwError "isem_reify: not a result:{indentExpr e}"
  let r := e.getArg! 2
  let st := e.getArg! 3
  if r.isConstOf cfg.retire then return ← effects st (← mkS ``LIFT.ISem.Stmt.ret #[])
  if r.isAppOfArity cfg.trap 2 then
    return ← effects st (← mkS ``LIFT.ISem.Stmt.trap #[r.getArg! 1, ← reifyE (r.getArg! 0)])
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
    alts := alts.push (← `(Lean.Parser.Term.matchAltExpr| | $instr => some ⟨_, $semId, $envT⟩))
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
