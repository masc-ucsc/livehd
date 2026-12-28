/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: `ISem` embedded in ISem+, with its meaning kept

Every `ISem` term is an ISem+ term (`embedE`, `embedS`), and runs the same:

- `ISem`'s one register file is the file `"x"` (`reg`, `wreg`), its CSRs the file `"csr"` (`csr`,
  `wcsr`, `rdcsr`, `wrcsr`), its memory the space `"mem"` (a load is a `read`, a store a `write`);
- its privilege is the named state element `"priv"`, its CSR access check the named function
  `"csrOK"`, its trap return the named effect `"xret"`;
- a typed variable is the variable at the same position; a constant is a literal.

`ofIface I` is `ISem`'s interface `I` seen as an ISem+ interface: each name above is `I`'s
operation. The theorems, once for every term:

- `embedE_eval`: an embedded expression's value is the expression's value (`Val.of`);
- `embedS_exec`, `embedS_run`: an embedded statement gives the statement's outcome (`Outcome.embed`)
  and the same final state;
- `embedE_ty`, `embedS_wt`: an embedded term passes ISem+'s type check (`isemDecls`), with the
  expression's sort.

So `ISem` terms keep their meaning in ISem+, and the compiler and the ISAs built on `ISem` stay as
they are until they move to ISem+.
-/
import LIFT.Desc.IR

namespace LIFT.Desc

open LIFT.ISem

/-! ## The embedding -/

/-- A variable's position. -/
def varIdx : {Γ : List Ty} → {t : Ty} → Var Γ t → Nat
  | _, _, .here => 0
  | _, _, .there v => varIdx v + 1

/-- An environment's values, the latest first. -/
def embedEnv : {Γ : List Ty} → Env Γ → List Val
  | _, .nil => []
  | _, .cons (t := t) v e => Val.of t v :: embedEnv e

theorem embedEnv_get : ∀ {Γ : List Ty} {t : Ty} (e : Env Γ) (v : Var Γ t),
    (embedEnv e)[varIdx v]? = some (Val.of t (e.get v))
  | _, _, .cons _ _, .here => rfl
  | _, _, .cons _ e, .there v => by
    simp only [embedEnv, varIdx, List.getElem?_cons_succ, Env.get_cons_there]
    exact embedEnv_get e v

/-- An `ISem` expression as an ISem+ expression. -/
def embedE {S : Sig} {Γ : List Ty} : {t : Ty} → Expr S Γ t → PExpr
  | _, .var v => .var (varIdx v)
  | _, .const (w := w) c => .lit w c.toNat
  | _, .bconst b => .blit b
  | _, .pc => .pc
  | _, .npc => .npc
  | _, .reg r => .reg "x" (embedE r)
  | _, .csr c => .reg "csr" (.lit S.cw c.toNat)
  | _, .add a b => .bin .add (embedE a) (embedE b)
  | _, .sub a b => .bin .sub (embedE a) (embedE b)
  | _, .mul a b => .bin .mul (embedE a) (embedE b)
  | _, .and a b => .bin .and (embedE a) (embedE b)
  | _, .or a b => .bin .or (embedE a) (embedE b)
  | _, .xor a b => .bin .xor (embedE a) (embedE b)
  | _, .not a => .not (embedE a)
  | _, .udiv a b => .bin .udiv (embedE a) (embedE b)
  | _, .urem a b => .bin .urem (embedE a) (embedE b)
  | _, .sdiv a b => .bin .sdiv (embedE a) (embedE b)
  | _, .srem a b => .bin .srem (embedE a) (embedE b)
  | _, .mulhss a b => .bin .mulhss (embedE a) (embedE b)
  | _, .mulhsu a b => .bin .mulhsu (embedE a) (embedE b)
  | _, .mulhuu a b => .bin .mulhuu (embedE a) (embedE b)
  | _, .shl a b => .sh .shl (embedE a) (embedE b)
  | _, .lshr a b => .sh .lshr (embedE a) (embedE b)
  | _, .ashr a b => .sh .ashr (embedE a) (embedE b)
  | _, .zext v a => .zext v (embedE a)
  | _, .sext v a => .sext v (embedE a)
  | _, .extract st l a => .extract st l (embedE a)
  | _, .concat a b => .concat (embedE a) (embedE b)
  | _, .ofBool b => .ofBool (embedE b)
  | _, .eq a b => .cmp .eq (embedE a) (embedE b)
  | _, .ult a b => .cmp .ult (embedE a) (embedE b)
  | _, .slt a b => .cmp .slt (embedE a) (embedE b)
  | _, .bit i a => .bit i (embedE a)
  | _, .band a b => .log .and (embedE a) (embedE b)
  | _, .bor a b => .log .or (embedE a) (embedE b)
  | _, .bnot a => .bnot (embedE a)
  | _, .ite c a b => .ite (embedE c) (embedE a) (embedE b)
  | _, .priv => .sreg "priv"
  | _, .csrOK c w => .call "csrOK" (.cons (embedE c) (.cons (embedE w) .nil))

/-- An `ISem` statement as an ISem+ statement. -/
def embedS {S : Sig} {C : Type} : {Γ : List Ty} → Stmt S C Γ → PStmt C
  | _, .ret => .ret
  | _, .trap c v => .trap c (embedE v)
  | _, .wreg r v k => .wreg "x" (embedE r) (embedE v) (embedS k)
  | _, .setpc v k => .setpc (embedE v) (embedS k)
  | _, .wcsr c v k => .wreg "csr" (.lit S.cw c.toNat) (embedE v) (embedS k)
  | _, .ite c a b => .ite (embedE c) (embedS a) (embedS b)
  | _, .load n a k => .load "mem" .read n (embedE a) (embedS k)
  | _, .store n a v k => .store "mem" .write n (embedE a) (embedE v) (embedS k)
  | _, .rdcsr c k => .rdreg "csr" (embedE c) (embedS k)
  | _, .wrcsr c v k => .wreg "csr" (embedE c) (embedE v) (embedS k)
  | _, .xret k => .eff "xret" .nil (embedS k)
  | _, .illegal => .illegal
  | _, .wait => .wait
  | _, .trapAt c a => .trapAt c (embedE a)

/-- An `ISem` outcome as an ISem+ outcome. -/
def _root_.LIFT.ISem.Outcome.embed {C : Type} {w : Nat} : Outcome C w → POutcome C
  | .retire => .retire
  | .trap c v => .trap c (.bv w v)
  | .illegal => .illegal
  | .wait => .wait
  | .trapAt c pc => .trapAt c (.bv w pc)

/-- `ISem`'s interface as an ISem+ interface: the names of the module header are its operations. -/
def ofIface {S : Sig} {C σ : Type} (I : Iface S C σ) : PIface C σ where
  pc s := .bv S.xlen (I.pc s)
  npc s := .bv S.xlen (I.npc s)
  setPc s v := I.setPc s (v.asBv S.xlen)
  param _ := default
  rdS s n := if n == "priv" then .bv S.xlen (I.priv s) else default
  wrS s _ _ := s
  rdR s f i :=
    if f == "x" then .bv S.xlen (I.rdReg s (i.asBv S.rw))
    else if f == "csr" then .bv S.xlen (I.rdCsr s (i.asBv S.cw))
    else default
  wrR s f i v :=
    if f == "x" then I.wrReg s (i.asBv S.rw) (v.asBv S.xlen)
    else if f == "csr" then I.wrCsr s (i.asBv S.cw) (v.asBv S.xlen)
    else s
  load s _ _ n a := ((I.rdMem s n (a.asBv S.xlen)).map (Val.bv (8 * n)), s)
  store s _ _ n a v := I.wrMem s n (a.asBv S.xlen) (v.asBv (8 * n))
  call s f as :=
    if f == "csrOK" then
      match as with
      | [c, w] => .bool (I.csrOK s (c.asBv S.cw) w.asBool)
      | _ => default
    else default
  eff s e _ := if e == "xret" then (.bv S.xlen (I.xret s).1, (I.xret s).2) else (default, s)

/-! ## The meaning is kept -/

@[simp] theorem Val.asBv_bv {w : Nat} (x : BitVec w) : (Val.bv w x).asBv w = x := by
  simp [Val.asBv]

@[simp] theorem Val.asBool_bool (b : Bool) : (Val.bool b).asBool = b := rfl

/-- **An embedded expression has the expression's value.** -/
theorem embedE_eval {S : Sig} {C σ : Type} (I : Iface S C σ) {Γ : List Ty} (env : Env Γ) (s : σ)
    (F : List (String × Val)) :
    ∀ {t : Ty} (e : Expr S Γ t), (embedE e).eval (ofIface I) F (embedEnv env) s = Val.of t (e.eval I env s) := by
  intro t e
  induction e with
  | var v => simp [embedE, PExpr.eval, Expr.eval, embedEnv_get]
  | const c => simp [embedE, PExpr.eval, Expr.eval, Val.of]
  | bconst b => rfl
  | pc => rfl
  | npc => rfl
  | reg r ih =>
    simp only [embedE, PExpr.eval, Expr.eval, ih]
    simp [ofIface, Val.of]
  | csr c => simp [embedE, PExpr.eval, Expr.eval, ofIface, Val.of]
  | add a b iha ihb | sub a b iha ihb | mul a b iha ihb | and a b iha ihb | or a b iha ihb
  | xor a b iha ihb | udiv a b iha ihb | urem a b iha ihb | sdiv a b iha ihb | srem a b iha ihb
  | mulhss a b iha ihb | mulhsu a b iha ihb | mulhuu a b iha ihb =>
    simp only [embedE, PExpr.eval, Expr.eval, iha, ihb, Val.of, Val.bin, Val.asBv_bv, BinOp.apply]
  | shl a b iha ihb | lshr a b iha ihb | ashr a b iha ihb =>
    simp only [embedE, PExpr.eval, Expr.eval, iha, ihb, Val.of, Val.sh, ShOp.apply]
  | not a ih => simp only [embedE, PExpr.eval, Expr.eval, ih, Val.of, Val.not]
  | zext v a ih => simp only [embedE, PExpr.eval, Expr.eval, ih, Val.of, Val.zext]
  | sext v a ih => simp only [embedE, PExpr.eval, Expr.eval, ih, Val.of, Val.sext]
  | extract st l a ih => simp only [embedE, PExpr.eval, Expr.eval, ih, Val.of, Val.extract]
  | concat a b iha ihb => simp only [embedE, PExpr.eval, Expr.eval, iha, ihb, Val.of, Val.concat]
  | ofBool b ih => simp only [embedE, PExpr.eval, Expr.eval, ih, Val.of, Val.ofBool]
  | eq a b iha ihb | ult a b iha ihb | slt a b iha ihb =>
    simp only [embedE, PExpr.eval, Expr.eval, iha, ihb, Val.of, Val.cmp, Val.asBv_bv, CmpOp.apply]
  | bit i a ih => simp only [embedE, PExpr.eval, Expr.eval, ih, Val.of, Val.bit]
  | band a b iha ihb | bor a b iha ihb =>
    simp only [embedE, PExpr.eval, Expr.eval, iha, ihb, Val.of, Val.asBool_bool, LogOp.apply]
  | bnot a ih => simp only [embedE, PExpr.eval, Expr.eval, ih, Val.of, Val.asBool_bool]
  | ite c a b ihc iha ihb =>
    simp only [embedE, PExpr.eval, Expr.eval, ihc, iha, ihb, Val.of, Val.asBool_bool]
    split <;> rfl
  | priv => simp [embedE, PExpr.eval, Expr.eval, ofIface, Val.of]
  | csrOK c w ihc ihw =>
    simp only [embedE, PExpr.eval, PArgs.eval, Expr.eval, ihc, ihw]
    simp [ofIface, Val.of]

/-- **An embedded statement gives the statement's outcome and final state.** -/
theorem embedS_exec {S : Sig} {C σ : Type} (I : Iface S C σ) (s0 : σ) (F : List (String × Val)) :
    ∀ {Γ : List Ty} (t : Stmt S C Γ) (env : Env Γ) (s : σ),
      (embedS t).exec (ofIface I) s0 F (embedEnv env) s =
        ((t.exec I s0 env s).1.embed, (t.exec I s0 env s).2) := by
  intro Γ t
  induction t with
  | ret => intro env s; rfl
  | trap c v => intro env s; simp [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of, Outcome.embed]
  | trapAt c a => intro env s; simp [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of, Outcome.embed]
  | illegal => intro env s; rfl
  | wait => intro env s; rfl
  | wreg r v k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of]
    rw [ih]; simp [ofIface]
  | setpc v k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of]
    rw [ih]; simp [ofIface]
  | wcsr c v k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of, PExpr.eval]
    rw [ih]; simp [ofIface]
  | wrcsr c v k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of]
    rw [ih]; simp [ofIface]
  | ite c a b iha ihb =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of, Val.asBool_bool]
    split
    · exact iha env s
    · exact ihb env s
  | load n a k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of]
    simp only [ofIface, Val.asBv_bv]
    cases I.rdMem s n (a.eval I env s0) with
    | ok v => exact ih (.cons v env) s
    | error e => rfl
  | store n a v k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of]
    simp only [ofIface, Val.asBv_bv]
    rcases I.wrMem s n (a.eval I env s0) (v.eval I env s0) with ⟨_ | e, s'⟩
    · exact ih env s'
    · rfl
  | rdcsr c k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, embedE_eval, Val.of]
    have h := ih (.cons (I.rdCsr s (c.eval I env s0)) env) s
    simp only [embedEnv, Val.of] at h
    rw [← h]; simp [ofIface]
  | xret k ih =>
    intro env s
    simp only [embedS, PStmt.exec, Stmt.exec, PArgs.eval]
    have h := ih (.cons (I.xret s).1 env) (I.xret s).2
    simp only [embedEnv, Val.of] at h
    rw [← h]; simp [ofIface]

/-- **An embedded instruction runs as the instruction**: from the state `s`, with the fields as the
bound values. -/
theorem embedS_run {S : Sig} {C σ : Type} (I : Iface S C σ) {Γ : List Ty} (t : Stmt S C Γ) (env : Env Γ)
    (s : σ) :
    (embedS t).exec (ofIface I) s [] (embedEnv env) s = ((t.run I env s).1.embed, (t.run I env s).2) :=
  embedS_exec I s [] t env s

/-! ## The embedding is well-typed -/

/-- What `ISem`'s interface declares, as ISem+ declarations. -/
def isemDecls (S : Sig) (causes : List String) : Decls where
  params  := []
  scalars := [(("priv", .bv S.xlen) : String × Ty)]
  files   := [(("x", S.rw, S.xlen) : String × Nat × Nat), (("csr", S.cw, S.xlen) : String × Nat × Nat)]
  spaces  := [(("mem", S.xlen) : String × Nat)]
  fns     := [(("csrOK", [(.bv S.cw : Ty), (.bool : Ty)], .bool) : String × List Ty × Ty)]
  effs    := [(("xret", [], .bv S.xlen) : String × List Ty × Ty)]
  causes  := causes
  pcw     := S.xlen
  tvw     := S.xlen

theorem varIdx_get : ∀ {Γ : List Ty} {t : Ty} (v : Var Γ t), Γ[varIdx v]? = some t
  | _, _, .here => rfl
  | _, _, .there v => by simpa [varIdx] using varIdx_get v

/-- **An embedded expression has the expression's sort.** -/
theorem embedE_ty {S : Sig} (causes : List String) {Γ : List Ty} (F : List (String × Ty)) :
    ∀ {t : Ty} (e : Expr S Γ t), (embedE e).ty? (isemDecls S causes) F Γ = some t := by
  intro t e
  induction e with
  | var v => simp [embedE, PExpr.ty?, varIdx_get]
  | const c => simp [embedE, PExpr.ty?, BitVec.isLt]
  | csr c => simp [embedE, PExpr.ty?, isemDecls, BitVec.isLt, List.lookup]
  | reg r ih =>
    simp only [embedE, PExpr.ty?, ih]
    simp [isemDecls]
  | priv => simp [embedE, PExpr.ty?, isemDecls, List.lookup]
  | csrOK c w ihc ihw =>
    simp only [embedE, PExpr.ty?, PArgs.tys?, ihc, ihw]
    simp [isemDecls]
  | ite c a b ihc iha ihb => simp [embedE, PExpr.ty?, ihc, iha, ihb]
  | _ => simp_all [embedE, PExpr.ty?, isemDecls]

/-- The trap causes a statement names. -/
def stmtCauses {S : Sig} {C : Type} : {Γ : List Ty} → Stmt S C Γ → List C
  | _, .trap c _ | _, .trapAt c _ => [c]
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .load _ _ k | _, .store _ _ _ k
  | _, .rdcsr _ k | _, .wrcsr _ _ k | _, .xret k => stmtCauses k
  | _, .ite _ a b => stmtCauses a ++ stmtCauses b
  | _, .ret | _, .illegal | _, .wait => []

section
variable (S : Sig) (cs : List String)
@[simp] theorem isemDecls_x : (isemDecls S cs).files.lookup "x" = some (S.rw, S.xlen) := by
  simp [isemDecls]
@[simp] theorem isemDecls_csr : (isemDecls S cs).files.lookup "csr" = some (S.cw, S.xlen) := by
  simp [isemDecls, List.lookup]
@[simp] theorem isemDecls_mem : (isemDecls S cs).spaces.lookup "mem" = some S.xlen := by
  simp [isemDecls]
@[simp] theorem isemDecls_xret : (isemDecls S cs).effs.lookup "xret" = some ([], .bv S.xlen) := by
  simp [isemDecls]
@[simp] theorem isemDecls_causes : (isemDecls S cs).causes = cs := rfl
@[simp] theorem isemDecls_pcw : (isemDecls S cs).pcw = S.xlen := rfl
@[simp] theorem isemDecls_tvw : (isemDecls S cs).tvw = S.xlen := rfl
end

/-- **An embedded statement passes the type check**, when the declarations name its trap causes. -/
theorem embedS_wt {S : Sig} (causes : List String) (F : List (String × Ty)) :
    ∀ {Γ : List Ty} (t : Stmt S String Γ), (∀ c ∈ stmtCauses t, c ∈ causes) →
      (embedS t).wt (isemDecls S causes) F Γ = true := by
  intro Γ t
  induction t with
  | ret | illegal | wait => intro _; rfl
  | trap c v | trapAt c v =>
    intro h
    have hc := h c (by simp [stmtCauses])
    simp [embedS, PStmt.wt, PExpr.hasTy, embedE_ty, hc]
  | ite c a b iha ihb =>
    intro h
    simp only [stmtCauses, List.mem_append] at h
    simp [embedS, PStmt.wt, PExpr.hasTy, embedE_ty, iha (fun x hx => h x (.inl hx)),
      ihb (fun x hx => h x (.inr hx))]
  | wreg r v k ih | setpc v k ih | wrcsr r v k ih =>
    intro h
    simp [embedS, PStmt.wt, PExpr.hasTy, embedE_ty, ih (fun x hx => h x hx)]
  | wcsr c v k ih =>
    intro h
    simp [embedS, PStmt.wt, PExpr.hasTy, embedE_ty, PExpr.ty?, BitVec.isLt, ih (fun x hx => h x hx)]
  | load n a k ih | rdcsr a k ih | xret k ih =>
    intro h
    simp [embedS, PStmt.wt, PExpr.hasTy, embedE_ty, PArgs.tys?, ih (fun x hx => h x hx)]
  | store n a v k ih =>
    intro h
    simp [embedS, PStmt.wt, PExpr.hasTy, embedE_ty, ih (fun x hx => h x hx)]

end LIFT.Desc
