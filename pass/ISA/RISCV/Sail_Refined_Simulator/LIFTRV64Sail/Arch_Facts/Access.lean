/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, facts of `RV64_Arch_Model` alone: the access predicate of a term

`Stmt.AccessOKG` asks a predicate of each access an `ISem` term makes along its run on one interface: `okR` of each
load, `okW` of each store, `wok` of each CSR write at a literal number, and the CSR check (or an accepted literal
number) of each CSR read or write at a computed number. It is the shared `Stmt.AccessOK` (`ISemSim.lean`) with
separate read and write predicates and guarded CSR writes. Two users:
- the frame of a term (`Arch_Facts/Frame.lean`, Sail-free): a term whose writes lie in a set changes memory only there;
- the bridge's simulation with guards (`Sail_Bridge/Sim.lean`, `SimG`, `Stmt.exec_simG`).

A definition only; Sail-free.
-/
import LIFT.ISem

namespace LIFT.ISem

/-- `Stmt.AccessOK` (`ISemSim.lean`) for `SimG`: a load needs `okR`, a store `okW`, a CSR write at a literal number
`wok`, a CSR read or write at a computed number the check or the literal sets (and `wok` for a write). -/
def Stmt.AccessOKG {S : Sig} {C σ : Type} (I : Iface S C σ) (okR okW : σ → Nat → BitVec S.xlen → Prop)
    (rdC wrC : BitVec S.cw → Bool) (wok : σ → BitVec S.cw → BitVec S.xlen → Prop) (s0 : σ) :
    {Γ : List Ty} → Env Γ → Stmt S C Γ → σ → Prop
  | _, _, .ret, _ => True
  | _, _, .trap _ _, _ => True
  | _, env, .wreg r v k, s => k.AccessOKG I okR okW rdC wrC wok s0 env (I.wrReg s (r.eval I env s0) (v.eval I env s0))
  | _, env, .setpc v k, s => k.AccessOKG I okR okW rdC wrC wok s0 env (I.setPc s (v.eval I env s0))
  | _, env, .wcsr c v k, s =>
    wok s c (v.eval I env s0) ∧ k.AccessOKG I okR okW rdC wrC wok s0 env (I.wrCsr s c (v.eval I env s0))
  | _, env, .ite c a b, s =>
    if (c.eval I env s0 : Bool) then a.AccessOKG I okR okW rdC wrC wok s0 env s
    else b.AccessOKG I okR okW rdC wrC wok s0 env s
  | _, env, .load n a k, s =>
    okR s n (a.eval I env s0) ∧
      ∀ v, I.rdMem s n (a.eval I env s0) = .ok v → k.AccessOKG I okR okW rdC wrC wok s0 (.cons v env) s
  | _, env, .store n a v k, s =>
    okW s n (a.eval I env s0) ∧
      ∀ s', I.wrMem s n (a.eval I env s0) (v.eval I env s0) = (none, s') → k.AccessOKG I okR okW rdC wrC wok s0 env s'
  | _, env, .rdcsr c k, s =>
    ((∃ w, I.csrOK s (c.eval I env s0) w = true) ∨ rdC (c.eval I env s0) = true) ∧
      k.AccessOKG I okR okW rdC wrC wok s0 (.cons (I.rdCsr s (c.eval I env s0)) env) s
  | _, env, .wrcsr c v k, s =>
    (I.csrOK s (c.eval I env s0) true = true ∨
        (wrC (c.eval I env s0) = true ∧ wok s (c.eval I env s0) (v.eval I env s0))) ∧
      k.AccessOKG I okR okW rdC wrC wok s0 env (I.wrCsr s (c.eval I env s0) (v.eval I env s0))
  | _, env, .xret k, s => k.AccessOKG I okR okW rdC wrC wok s0 (.cons (I.xret s).1 env) (I.xret s).2
  | _, _, .illegal, _ => True
  | _, _, .wait, _ => True
  | _, _, .trapAt _ _, _ => True


end LIFT.ISem
