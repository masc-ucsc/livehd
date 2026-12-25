/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: one simulation theorem for every `ISem` term

Two interfaces `I₁ : Iface S C σ₁` and `I₂ : Iface S C σ₂` (`ISem.lean`) run the same terms on two
kinds of state, for example a reference model's machine and another model's state. If a relation
`R` between the two kinds of state is kept by each interface operation (`Sim`), then running any
term on the two keeps `R` and gives the same outcome (`Stmt.exec_sim`, `Stmt.run_sim`). The theorem
is proved once, by induction on `Stmt` (and on `Expr` for the reads); an instance proves only the
operation lemmas.

Not every operation needs to agree everywhere:
- memory operations agree where `ok` says (for RISC-V: an aligned access to RAM, not a device);
  `Stmt.AccessOK` says that every load and store a run reaches satisfies `ok`, following the run on
  `I₁`;
- CSR reads and writes at a literal number agree for the numbers `rdC` and `wrC` accept; `Expr.csrsIn`
  and `Stmt.csrsIn` check, syntactically, that a term reads and writes only those;
- CSR reads and writes at a computed number (`rdcsr`, `wrcsr`, milestone M4) agree where the first
  interface's own access check passes; `Stmt.AccessOK` says that every one a run reaches passes it. The
  privilege, the access check and the trap return agree everywhere (`Sim.priv`, `Sim.csrOK`, `Sim.xret`).

Generator milestone G2 (`pass/ISA/Generator/README.md`): RISC-V's `RV32_Arch_Model` and Sail's state are its first
instance (`LIFTRV32Sail/Sail_Bridge/ISemSail.lean`).
-/
import LIFT.ISem

namespace LIFT.ISem

/-! ## What a term touches -/

/-- Every CSR the expression reads at a literal number is one `rd` accepts. -/
def Expr.csrsIn {S : Sig} {Γ : List Ty} (rd : BitVec S.cw → Bool) : {t : Ty} → Expr S Γ t → Bool
  | _, .var _ | _, .const _ | _, .bconst _ | _, .pc | _, .npc => true
  | _, .csr c => rd c
  | _, .reg r | _, .not r | _, .zext _ r | _, .sext _ r | _, .extract _ _ r | _, .ofBool r | _, .bit _ r
  | _, .bnot r => r.csrsIn rd
  | _, .add a b | _, .sub a b | _, .mul a b | _, .and a b | _, .or a b | _, .xor a b | _, .udiv a b
  | _, .urem a b | _, .sdiv a b | _, .srem a b | _, .mulhss a b | _, .mulhsu a b | _, .mulhuu a b
  | _, .shl a b | _, .lshr a b | _, .ashr a b | _, .concat a b | _, .eq a b | _, .ult a b | _, .slt a b
  | _, .band a b | _, .bor a b => a.csrsIn rd && b.csrsIn rd
  | _, .ite c a b => c.csrsIn rd && a.csrsIn rd && b.csrsIn rd
  | _, .priv => true
  | _, .csrOK c w => c.csrsIn rd && w.csrsIn rd

/-- Every CSR the statement reads at a literal number is one `rd` accepts, and every CSR it writes at
a literal number one `wr` accepts. The reads and writes at a computed number (`rdcsr`, `wrcsr`) are
checked by `AccessOK` against the interface's access check instead; here only their expressions. -/
def Stmt.csrsIn {S : Sig} {C : Type} (rd wr : BitVec S.cw → Bool) : {Γ : List Ty} → Stmt S C Γ → Bool
  | _, .ret => true
  | _, .trap _ v => v.csrsIn rd
  | _, .wreg r v k => r.csrsIn rd && v.csrsIn rd && k.csrsIn rd wr
  | _, .setpc v k => v.csrsIn rd && k.csrsIn rd wr
  | _, .wcsr c v k => wr c && v.csrsIn rd && k.csrsIn rd wr
  | _, .ite c a b => c.csrsIn rd && a.csrsIn rd wr && b.csrsIn rd wr
  | _, .load _ a k => a.csrsIn rd && k.csrsIn rd wr
  | _, .store _ a v k => a.csrsIn rd && v.csrsIn rd && k.csrsIn rd wr
  | _, .rdcsr c k => c.csrsIn rd && k.csrsIn rd wr
  | _, .wrcsr c v k => c.csrsIn rd && v.csrsIn rd && k.csrsIn rd wr
  | _, .xret k => k.csrsIn rd wr
  | _, .illegal | _, .wait => true
  | _, .trapAt _ x => x.csrsIn rd

/-- Every load and store that the run of `t` on `I` reaches (from the current state `s`, with `s0`
the state before the instruction) satisfies `ok`: the state it reads or writes, its width, its
address. Every CSR read at a computed number it reaches passes `I`'s access check (for some write
flag), and every CSR write at a computed number passes it as a write. Branches not taken and the rest
after a fault ask nothing. -/
def Stmt.AccessOK {S : Sig} {C σ : Type} (I : Iface S C σ) (ok : σ → Nat → BitVec S.xlen → Prop) (s0 : σ) :
    {Γ : List Ty} → Env Γ → Stmt S C Γ → σ → Prop
  | _, _, .ret, _ => True
  | _, _, .trap _ _, _ => True
  | _, env, .wreg r v k, s => k.AccessOK I ok s0 env (I.wrReg s (r.eval I env s0) (v.eval I env s0))
  | _, env, .setpc v k, s => k.AccessOK I ok s0 env (I.setPc s (v.eval I env s0))
  | _, env, .wcsr c v k, s => k.AccessOK I ok s0 env (I.wrCsr s c (v.eval I env s0))
  | _, env, .ite c a b, s =>
    if (c.eval I env s0 : Bool) then a.AccessOK I ok s0 env s else b.AccessOK I ok s0 env s
  | _, env, .load n a k, s =>
    ok s n (a.eval I env s0) ∧ ∀ v, I.rdMem s n (a.eval I env s0) = .ok v → k.AccessOK I ok s0 (.cons v env) s
  | _, env, .store n a v k, s =>
    ok s n (a.eval I env s0) ∧
      ∀ s', I.wrMem s n (a.eval I env s0) (v.eval I env s0) = (none, s') → k.AccessOK I ok s0 env s'
  | _, env, .rdcsr c k, s =>
    (∃ w, I.csrOK s (c.eval I env s0) w = true) ∧
      k.AccessOK I ok s0 (.cons (I.rdCsr s (c.eval I env s0)) env) s
  | _, env, .wrcsr c v k, s =>
    I.csrOK s (c.eval I env s0) true = true ∧ k.AccessOK I ok s0 env (I.wrCsr s (c.eval I env s0) (v.eval I env s0))
  | _, env, .xret k, s => k.AccessOK I ok s0 (.cons (I.xret s).1 env) (I.xret s).2
  | _, _, .illegal, _ => True
  | _, _, .wait, _ => True
  | _, _, .trapAt _ _, _ => True

/-! ## The simulation -/

/-- `R` is a simulation between `I₁` and `I₂`, operation by operation: under `R`, reads agree and
writes keep `R`. CSR reads agree where `rdC` accepts the number, CSR writes keep `R` where `wrC`
does, memory operations agree and keep `R` where `ok` accepts the access (on `I₁`'s state). The
privilege, the CSR access check and the trap return agree everywhere; CSR reads also agree, and CSR
writes keep `R`, where `I₁`'s access check passes (`rdCsrChk`, `wrCsrChk`: the reads and writes at a
computed number). -/
structure Sim {S : Sig} {C σ₁ σ₂ : Type} (I₁ : Iface S C σ₁) (I₂ : Iface S C σ₂) (R : σ₁ → σ₂ → Prop)
    (ok : σ₁ → Nat → BitVec S.xlen → Prop) (rdC wrC : BitVec S.cw → Bool) : Prop where
  pc : ∀ {a s}, R a s → I₂.pc s = I₁.pc a
  npc : ∀ {a s}, R a s → I₂.npc s = I₁.npc a
  rdReg : ∀ {a s} (r : BitVec S.rw), R a s → I₂.rdReg s r = I₁.rdReg a r
  rdCsr : ∀ {a s} (c : BitVec S.cw), R a s → rdC c = true → I₂.rdCsr s c = I₁.rdCsr a c
  setPc : ∀ {a s} (v : BitVec S.xlen), R a s → R (I₁.setPc a v) (I₂.setPc s v)
  wrReg : ∀ {a s} (r : BitVec S.rw) (v : BitVec S.xlen), R a s → R (I₁.wrReg a r v) (I₂.wrReg s r v)
  wrCsr : ∀ {a s} (c : BitVec S.cw) (v : BitVec S.xlen), R a s → wrC c = true →
    R (I₁.wrCsr a c v) (I₂.wrCsr s c v)
  rdMem : ∀ {a s} (n : Nat) (x : BitVec S.xlen), R a s → ok a n x → I₂.rdMem s n x = I₁.rdMem a n x
  wrMem : ∀ {a s} (n : Nat) (x : BitVec S.xlen) (v : BitVec (8 * n)), R a s → ok a n x →
    (I₂.wrMem s n x v).1 = (I₁.wrMem a n x v).1 ∧ R (I₁.wrMem a n x v).2 (I₂.wrMem s n x v).2
  priv : ∀ {a s}, R a s → I₂.priv s = I₁.priv a
  csrOK : ∀ {a s} (c : BitVec S.cw) (w : Bool), R a s → I₂.csrOK s c w = I₁.csrOK a c w
  rdCsrChk : ∀ {a s} (c : BitVec S.cw) (w : Bool), R a s → I₁.csrOK a c w = true → I₂.rdCsr s c = I₁.rdCsr a c
  wrCsrChk : ∀ {a s} (c : BitVec S.cw) (v : BitVec S.xlen), R a s → I₁.csrOK a c true = true →
    R (I₁.wrCsr a c v) (I₂.wrCsr s c v)
  xret : ∀ {a s}, R a s → (I₂.xret s).1 = (I₁.xret a).1 ∧ R (I₁.xret a).2 (I₂.xret s).2

section
variable {S : Sig} {C σ₁ σ₂ : Type} {I₁ : Iface S C σ₁} {I₂ : Iface S C σ₂} {R : σ₁ → σ₂ → Prop}
  {ok : σ₁ → Nat → BitVec S.xlen → Prop} {rdC wrC : BitVec S.cw → Bool}

/-- Under a simulation, an expression that reads only accepted CSRs has the same value on related
states. -/
theorem Expr.eval_sim (hS : Sim I₁ I₂ R ok rdC wrC) {a : σ₁} {s : σ₂} (h : R a s) {Γ : List Ty}
    (env : Env Γ) {t : Ty} (e : Expr S Γ t) (he : e.csrsIn rdC = true) :
    e.eval I₂ env s = e.eval I₁ env a := by
  induction e with
  | pc => exact hS.pc h
  | npc => exact hS.npc h
  | csr c => exact hS.rdCsr c h he
  | reg r ih =>
    simp only [Expr.csrsIn] at he
    simp only [Expr.eval, ih he]
    exact hS.rdReg _ h
  | ite c x y ihc ihx ihy =>
    simp only [Expr.csrsIn, Bool.and_eq_true] at he
    simp only [Expr.eval, ihc he.1.1, ihx he.1.2, ihy he.2]
  | var | const | bconst => rfl
  | not _ ih | zext _ _ ih | sext _ _ ih | extract _ _ _ ih | ofBool _ ih | bit _ _ ih | bnot _ ih =>
    simp only [Expr.csrsIn] at he
    simp only [Expr.eval, ih he]
  | add _ _ iha ihb | sub _ _ iha ihb | mul _ _ iha ihb | and _ _ iha ihb | or _ _ iha ihb
  | xor _ _ iha ihb | udiv _ _ iha ihb | urem _ _ iha ihb | sdiv _ _ iha ihb | srem _ _ iha ihb
  | mulhss _ _ iha ihb | mulhsu _ _ iha ihb | mulhuu _ _ iha ihb | shl _ _ iha ihb | lshr _ _ iha ihb
  | ashr _ _ iha ihb | concat _ _ iha ihb | eq _ _ iha ihb | ult _ _ iha ihb | slt _ _ iha ihb
  | band _ _ iha ihb | bor _ _ iha ihb =>
    simp only [Expr.csrsIn, Bool.and_eq_true] at he
    simp only [Expr.eval, iha he.1, ihb he.2]
  | priv => exact hS.priv h
  | csrOK c w ihc ihw =>
    simp only [Expr.csrsIn, Bool.and_eq_true] at he
    simp only [Expr.eval, ihc he.1, ihw he.2]
    exact hS.csrOK _ _ h

/-- **The simulation theorem.** Under a simulation `R`, running a term on `I₁` from `a` and on `I₂`
from `s` gives the same outcome and related final states, when `R` holds of the states before the
instruction (`a0`, `s0`, what expressions read) and of the current ones, the term reads and writes
only accepted CSRs, and every access the run on `I₁` reaches is accepted. -/
theorem Stmt.exec_sim (hS : Sim I₁ I₂ R ok rdC wrC) {a0 : σ₁} {s0 : σ₂} (h0 : R a0 s0) :
    ∀ {Γ : List Ty} (env : Env Γ) (t : Stmt S C Γ) (a : σ₁) (s : σ₂), R a s → t.csrsIn rdC wrC = true →
      t.AccessOK I₁ ok a0 env a →
      (t.exec I₂ s0 env s).1 = (t.exec I₁ a0 env a).1 ∧ R (t.exec I₁ a0 env a).2 (t.exec I₂ s0 env s).2
  | _, _, .ret, _, _, h, _, _ => ⟨rfl, h⟩
  | _, env, .trap c v, _, _, h, hc, _ => by
    simp only [Stmt.csrsIn] at hc
    refine ⟨?_, h⟩
    simp only [Stmt.exec, Expr.eval_sim hS h0 env v hc]
  | _, env, .wreg r v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env r hc.1.1, Expr.eval_sim hS h0 env v hc.1.2]
    exact Stmt.exec_sim hS h0 env k _ _ (hS.wrReg _ _ h) hc.2 hok
  | _, env, .setpc v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env v hc.1]
    exact Stmt.exec_sim hS h0 env k _ _ (hS.setPc _ h) hc.2 hok
  | _, env, .wcsr c v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env v hc.1.2]
    exact Stmt.exec_sim hS h0 env k _ _ (hS.wrCsr _ _ h hc.1.1) hc.2 hok
  | _, env, .ite c x y, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env c hc.1.1]
    split
    · next hcv =>
      simp only [hcv, ↓reduceIte] at hok
      exact Stmt.exec_sim hS h0 env x a s h hc.1.2 hok
    · next hcv =>
      simp only [hcv, Bool.false_eq_true, ↓reduceIte] at hok
      exact Stmt.exec_sim hS h0 env y a s h hc.2 hok
  | _, env, .load n x k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env x hc.1, hS.rdMem n _ h hok.1]
    split
    · next v hv => exact Stmt.exec_sim hS h0 (.cons v env) k a s h hc.2 (hok.2 v hv)
    · exact ⟨rfl, h⟩
  | _, env, .store n x v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env x hc.1.1, Expr.eval_sim hS h0 env v hc.1.2]
    obtain ⟨h1, h2⟩ := hS.wrMem n (x.eval I₁ env a0) (v.eval I₁ env a0) h hok.1
    obtain ⟨hok1, hok2⟩ := hok
    revert h1 h2 hok2
    cases I₂.wrMem s n (x.eval I₁ env a0) (v.eval I₁ env a0) with
    | mk o₂ s₂ =>
      cases I₁.wrMem a n (x.eval I₁ env a0) (v.eval I₁ env a0) with
      | mk o₁ a₁ =>
        intro h1 h2 hok2
        simp only at h1 h2
        subst h1
        cases o₂ with
        | none => exact Stmt.exec_sim hS h0 env k a₁ s₂ h2 hc.2 (hok2 a₁ rfl)
        | some e => exact ⟨rfl, h2⟩
  | _, env, .rdcsr c k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    obtain ⟨⟨w, hw⟩, hk⟩ := hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env c hc.1, hS.rdCsrChk _ w h hw]
    exact Stmt.exec_sim hS h0 _ k a s h hc.2 hk
  | _, env, .wrcsr c v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOK] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env c hc.1.1, Expr.eval_sim hS h0 env v hc.1.2]
    exact Stmt.exec_sim hS h0 env k _ _ (hS.wrCsrChk _ _ h hok.1) hc.2 hok.2
  | _, env, .xret k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn] at hc
    simp only [Stmt.AccessOK] at hok
    obtain ⟨h1, h2⟩ := hS.xret h
    simp only [Stmt.exec, h1]
    exact Stmt.exec_sim hS h0 _ k _ _ h2 hc hok
  | _, _, .illegal, _, _, h, _, _ => ⟨rfl, h⟩
  | _, _, .wait, _, _, h, _, _ => ⟨rfl, h⟩
  | _, env, .trapAt c x, _, _, h, hc, _ => by
    simp only [Stmt.csrsIn] at hc
    refine ⟨?_, h⟩
    simp only [Stmt.exec, Expr.eval_sim hS h0 env x hc]

/-- **The simulation theorem**, for a whole instruction: from related states, a term that reads and
writes only accepted CSRs and whose every access on `I₁` is accepted gives the same outcome on both
interfaces and related final states. -/
theorem Stmt.run_sim (hS : Sim I₁ I₂ R ok rdC wrC) {Γ : List Ty} (t : Stmt S C Γ) (env : Env Γ)
    {a : σ₁} {s : σ₂} (h : R a s) (hc : t.csrsIn rdC wrC = true) (hok : t.AccessOK I₁ ok a env a) :
    (t.run I₂ env s).1 = (t.run I₁ env a).1 ∧ R (t.run I₁ env a).2 (t.run I₂ env s).2 :=
  Stmt.exec_sim hS h env t a s h hc hok

end

end LIFT.ISem
