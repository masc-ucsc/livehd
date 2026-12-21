/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the simulation between `Arch_Model`'s interface and Sail's

Route 1's RV32 `sailSim` (`LIFTRV32Sail/Sail_Bridge/ISemSail.lean`) at RV64, with S, U and Sv39. `Rel` (`Rel.lean`) is a
simulation between `Arch_Model`'s `ISem` interface `archIface` (`ISemIface.lean`) and Sail's `sailIface64`
(`Iface.lean`), operation by operation (`sailSimG64`):
- the pc, `nextPC`, the registers, the privilege, the CSR access check: Sail's reads under `Rel` give `Arch_Model`'s;
- the CSRs read at a literal number (`csrRd64`: `mstatus`, `misa`, `sepc`, `menvcfg`, `senvcfg`, the reservation's
  two numbers) and the CSRs read and written where `Arch_Model`'s check passes (`Rel.rdCsrIface`, `Rel.wrCsrIface`);
- the effects at their numbers (`csrWr64`): the reservation, SRET's return (`Rel.exception_handler_sret`) and
  SFENCE.VMA's flush (`Rel.flush_TLB`) everywhere; the reservation's translated address, the TLB fills and SC's check
  where the bridge covers the translation (`wok64`, `XlatW`);
- memory where the bridge covers the translation (`XlatW`: Bare, or Sv39 with every PTE the walk may read in RAM
  outside the windows) and, at the physical address it gives, the access is accepted (`MemOK`: its bytes in RAM,
  outside the CLINT and the HTIF window; or `HtifOK`: 4 bytes in HTIF's window, the device's read and write,
  `Device.lean`; a write of 0 bytes, SC's check that its address translates, needs nothing more);
- MRET's trap return (`Rel.exception_handler_mret`).

**The class.** Translation is Sail's `translateAddr` on Sail's side and `Arch_Model`'s `translateAddr` (`Vmem.lean`: the
Sv39 walk and the TLB) on `Arch_Model`'s. Their equality under `Rel` is proved for Bare and for Sv39 when the walk reads
RAM (`Rel.translateAddr_eq`, `Xlat.lean`; `XlatW`, `XlatIdem.lean`). So the simulation's memory accesses and the effect
writes that translate (`resAddrCsr`, `xlatRCsr`, `xlatRWCsr`, `resChkCsr`) are accepted where `XlatW` holds
(`Rel.sail_rdMem_gen`, `Rel.sail_wrMem_gen`, `Rel.fill`); every other operation, in every privilege and translation
mode. An AMO's accesses in RAM alone (`memRAMR64`, `memRAMW64`: a translation that succeeds, the bytes at its physical
address in RAM outside the windows) are what `Arch_Model`'s AMO fix-up needs to stay idle.

**The simulation theorem with guards** (`Stmt.run_simG`). The shared `Sim` (`pass/ISA/Shared/LIFT/ISemSim.lean`) takes
every CSR write at an accepted literal number unconditionally and one access predicate for reads and writes. `SimG`
guards a literal CSR write by a predicate of `Arch_Model`'s state, the number and the value (`wok`), and takes one access
predicate for reads (`okR`) and one for writes (`okW`); `Stmt.AccessOKG` asks for them along `Arch_Model`'s run, and
`Stmt.exec_simG` is the shared `Stmt.exec_sim` with them, proved the same way (by induction on `Stmt`).

Built by lake only: it imports the Sail model.
-/
import LIFT.ISemSim
import LIFTRV64Sail.Sail_Bridge.XlatIdem

set_option linter.unusedSimpArgs false

namespace LIFT.ISem

/-! ## The simulation theorem, with guarded CSR writes and separate access predicates -/

/-- A simulation between two `ISem` interfaces (the shared `Sim`), with a guard `wok` on the CSR writes at an accepted
literal number and separate access predicates for reads (`okR`) and writes (`okW`). -/
structure SimG {S : Sig} {C σ₁ σ₂ : Type} (I₁ : Iface S C σ₁) (I₂ : Iface S C σ₂) (R : σ₁ → σ₂ → Prop)
    (okR okW : σ₁ → Nat → BitVec S.xlen → Prop) (rdC wrC : BitVec S.cw → Bool)
    (wok : σ₁ → BitVec S.cw → BitVec S.xlen → Prop) : Prop where
  pc : ∀ {a s}, R a s → I₂.pc s = I₁.pc a
  npc : ∀ {a s}, R a s → I₂.npc s = I₁.npc a
  rdReg : ∀ {a s} (r : BitVec S.rw), R a s → I₂.rdReg s r = I₁.rdReg a r
  rdCsr : ∀ {a s} (c : BitVec S.cw), R a s → rdC c = true → I₂.rdCsr s c = I₁.rdCsr a c
  setPc : ∀ {a s} (v : BitVec S.xlen), R a s → R (I₁.setPc a v) (I₂.setPc s v)
  wrReg : ∀ {a s} (r : BitVec S.rw) (v : BitVec S.xlen), R a s → R (I₁.wrReg a r v) (I₂.wrReg s r v)
  wrCsr : ∀ {a s} (c : BitVec S.cw) (v : BitVec S.xlen), R a s → wrC c = true → wok a c v →
    R (I₁.wrCsr a c v) (I₂.wrCsr s c v)
  rdMem : ∀ {a s} (n : Nat) (x : BitVec S.xlen), R a s → okR a n x → I₂.rdMem s n x = I₁.rdMem a n x
  wrMem : ∀ {a s} (n : Nat) (x : BitVec S.xlen) (v : BitVec (8 * n)), R a s → okW a n x →
    (I₂.wrMem s n x v).1 = (I₁.wrMem a n x v).1 ∧ R (I₁.wrMem a n x v).2 (I₂.wrMem s n x v).2
  priv : ∀ {a s}, R a s → I₂.priv s = I₁.priv a
  csrOK : ∀ {a s} (c : BitVec S.cw) (w : Bool), R a s → I₂.csrOK s c w = I₁.csrOK a c w
  rdCsrChk : ∀ {a s} (c : BitVec S.cw) (w : Bool), R a s → I₁.csrOK a c w = true → I₂.rdCsr s c = I₁.rdCsr a c
  wrCsrChk : ∀ {a s} (c : BitVec S.cw) (v : BitVec S.xlen), R a s → I₁.csrOK a c true = true →
    R (I₁.wrCsr a c v) (I₂.wrCsr s c v)
  xret : ∀ {a s}, R a s → (I₂.xret s).1 = (I₁.xret a).1 ∧ R (I₁.xret a).2 (I₂.xret s).2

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

section
variable {S : Sig} {C σ₁ σ₂ : Type} {I₁ : Iface S C σ₁} {I₂ : Iface S C σ₂} {R : σ₁ → σ₂ → Prop}
  {okR okW : σ₁ → Nat → BitVec S.xlen → Prop} {rdC wrC : BitVec S.cw → Bool}
  {wok : σ₁ → BitVec S.cw → BitVec S.xlen → Prop}

/-- Under `SimG`, an expression that reads only accepted CSRs has the same value on related states (the shared
`Expr.eval_sim`). -/
theorem Expr.eval_simG (hS : SimG I₁ I₂ R okR okW rdC wrC wok) {a : σ₁} {s : σ₂} (h : R a s) {Γ : List Ty}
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

/-- **The simulation theorem** (the shared `Stmt.exec_sim`), with `SimG` and `Stmt.AccessOKG`. -/
theorem Stmt.exec_simG (hS : SimG I₁ I₂ R okR okW rdC wrC wok) {a0 : σ₁} {s0 : σ₂} (h0 : R a0 s0) :
    ∀ {Γ : List Ty} (env : Env Γ) (t : Stmt S C Γ) (a : σ₁) (s : σ₂), R a s → t.csrsIn rdC wrC = true →
      t.AccessOKG I₁ okR okW rdC wrC wok a0 env a →
      (t.exec I₂ s0 env s).1 = (t.exec I₁ a0 env a).1 ∧ R (t.exec I₁ a0 env a).2 (t.exec I₂ s0 env s).2
  | _, _, .ret, _, _, h, _, _ => ⟨rfl, h⟩
  | _, env, .trap c v, _, _, h, hc, _ => by
    simp only [Stmt.csrsIn] at hc
    refine ⟨?_, h⟩
    simp only [Stmt.exec, Expr.eval_simG hS h0 env v hc]
  | _, env, .wreg r v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    simp only [Stmt.exec, Expr.eval_simG hS h0 env r hc.1.1, Expr.eval_simG hS h0 env v hc.1.2]
    exact Stmt.exec_simG hS h0 env k _ _ (hS.wrReg _ _ h) hc.2 hok
  | _, env, .setpc v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    simp only [Stmt.exec, Expr.eval_simG hS h0 env v hc.1]
    exact Stmt.exec_simG hS h0 env k _ _ (hS.setPc _ h) hc.2 hok
  | _, env, .wcsr c v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    simp only [Stmt.exec, Expr.eval_simG hS h0 env v hc.1.2]
    exact Stmt.exec_simG hS h0 env k _ _ (hS.wrCsr _ _ h hc.1.1 hok.1) hc.2 hok.2
  | _, env, .ite c x y, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    simp only [Stmt.exec, Expr.eval_simG hS h0 env c hc.1.1]
    split
    · next hcv =>
      simp only [hcv, ↓reduceIte] at hok
      exact Stmt.exec_simG hS h0 env x a s h hc.1.2 hok
    · next hcv =>
      simp only [hcv, Bool.false_eq_true, ↓reduceIte] at hok
      exact Stmt.exec_simG hS h0 env y a s h hc.2 hok
  | _, env, .load n x k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    simp only [Stmt.exec, Expr.eval_simG hS h0 env x hc.1, hS.rdMem n _ h hok.1]
    split
    · next v hv => exact Stmt.exec_simG hS h0 (.cons v env) k a s h hc.2 (hok.2 v hv)
    · exact ⟨rfl, h⟩
  | _, env, .store n x v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    simp only [Stmt.exec, Expr.eval_simG hS h0 env x hc.1.1, Expr.eval_simG hS h0 env v hc.1.2]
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
        | none => exact Stmt.exec_simG hS h0 env k a₁ s₂ h2 hc.2 (hok2 a₁ rfl)
        | some e => exact ⟨rfl, h2⟩
  | _, env, .rdcsr c k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    obtain ⟨hw, hk⟩ := hok
    have hrd : I₂.rdCsr s (c.eval I₁ env a0) = I₁.rdCsr a (c.eval I₁ env a0) := by
      rcases hw with ⟨w, hw⟩ | hw
      · exact hS.rdCsrChk _ w h hw
      · exact hS.rdCsr _ h hw
    simp only [Stmt.exec, Expr.eval_simG hS h0 env c hc.1, hrd]
    exact Stmt.exec_simG hS h0 _ k a s h hc.2 hk
  | _, env, .wrcsr c v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKG] at hok
    simp only [Stmt.exec, Expr.eval_simG hS h0 env c hc.1.1, Expr.eval_simG hS h0 env v hc.1.2]
    have hr : R (I₁.wrCsr a (c.eval I₁ env a0) (v.eval I₁ env a0)) (I₂.wrCsr s (c.eval I₁ env a0) (v.eval I₁ env a0)) := by
      rcases hok.1 with hw | ⟨hw, hg⟩
      · exact hS.wrCsrChk _ _ h hw
      · exact hS.wrCsr _ _ h hw hg
    exact Stmt.exec_simG hS h0 env k _ _ hr hc.2 hok.2
  | _, env, .xret k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn] at hc
    simp only [Stmt.AccessOKG] at hok
    obtain ⟨h1, h2⟩ := hS.xret h
    simp only [Stmt.exec, h1]
    exact Stmt.exec_simG hS h0 _ k _ _ h2 hc hok
  | _, _, .illegal, _, _, h, _, _ => ⟨rfl, h⟩
  | _, _, .wait, _, _, h, _, _ => ⟨rfl, h⟩
  | _, env, .trapAt c x, _, _, h, hc, _ => by
    simp only [Stmt.csrsIn] at hc
    refine ⟨?_, h⟩
    simp only [Stmt.exec, Expr.eval_simG hS h0 env x hc]

/-- **The simulation theorem, for a whole instruction** (the shared `Stmt.run_sim`), with `SimG`. -/
theorem Stmt.run_simG (hS : SimG I₁ I₂ R okR okW rdC wrC wok) {Γ : List Ty} (t : Stmt S C Γ) (env : Env Γ)
    {a : σ₁} {s : σ₂} (h : R a s) (hc : t.csrsIn rdC wrC = true)
    (hok : t.AccessOKG I₁ okR okW rdC wrC wok a env a) :
    (t.run I₂ env s).1 = (t.run I₁ env a).1 ∧ R (t.run I₁ env a).2 (t.run I₂ env s).2 :=
  Stmt.exec_simG hS h env t a s h hc hok

end

end LIFT.ISem

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (archIface archRdCsr archWrCsr archRdMem archWrMem resValidCsr resAddrCsr xlatRCsr xlatRWCsr
  resChkCsr sretCsr sfenceCsr isemSig64 archRun toResult)

variable {a : Arch_Model.Machine} {s : St}

/-! ## The class: translation Bare -/

/-- **Translation is Bare** for a data access on `Arch_Model`'s machine: Machine mode with `MPRV` 0 (or `MPRV` 1 with
MPP Machine), or `satp`'s mode Bare. `Arch_Model`'s state alone decides it. -/
def XlatBare (a : Arch_Model.Machine) : Prop :=
  Arch_Model.translationMode a (Arch_Model.effectivePrivilege .Read a.csr.mstatus a.priv) = .Bare

instance (a : Arch_Model.Machine) : Decidable (XlatBare a) := inferInstanceAs (Decidable (_ = _))

theorem read_ne_fetch : AccessType.Read Data ≠ AccessType.InstructionFetch () := fun h => by cases h
theorem write_ne_fetch : AccessType.Write Data ≠ AccessType.InstructionFetch () := fun h => by cases h
theorem rw_ne_fetch : AccessType.ReadWrite (Data, Data) ≠ AccessType.InstructionFetch () := fun h => by cases h

theorem effPriv_write (a : Arch_Model.Machine) :
    Arch_Model.effectivePrivilege .Write a.csr.mstatus a.priv =
      Arch_Model.effectivePrivilege .Read a.csr.mstatus a.priv := rfl

theorem effPriv_rw (a : Arch_Model.Machine) :
    Arch_Model.effectivePrivilege .ReadWrite a.csr.mstatus a.priv =
      Arch_Model.effectivePrivilege .Read a.csr.mstatus a.priv := rfl

/-- `Arch_Model`'s translation of a data access where translation is Bare: the address, the machine unchanged. -/
theorem arch_xlat_bare (hb : XlatBare a) (v : BitVec 64) :
    ∀ ac, ac ≠ .InstructionFetch → Arch_Model.translateAddr a v ac = (.Ok v, a)
  | .Read, _ => by simp only [Arch_Model.translateAddr]; rw [show _ = _ from hb]
  | .Write, _ => by simp only [Arch_Model.translateAddr]; rw [effPriv_write, show _ = _ from hb]
  | .ReadWrite, _ => by simp only [Arch_Model.translateAddr]; rw [effPriv_rw, show _ = _ from hb]
  | .InstructionFetch, h => absurd rfl h

theorem effPrivA_data (t : AccessType Unit) (ht : t ≠ .InstructionFetch ()) (a : Arch_Model.Machine) :
    effPrivA t a = Arch_Model.effectivePrivilege .Read a.csr.mstatus a.priv := by
  have hb : (t != AccessType.InstructionFetch ()) = true := by
    cases t <;> first | rfl | exact absurd rfl ht
  simp only [effPrivA, Arch_Model.effectivePrivilege, hb, Bool.true_and]
  rfl

/-- Sail's translation of a data access where `Arch_Model`'s translation is Bare: the address, the state unchanged. -/
theorem Rel.xlat_bare (h : Rel a s) (hb : XlatBare a) (t : AccessType Unit) (ht : t ≠ .InstructionFetch ())
    (v : BitVec 64) :
    LeanRV64IMAC.Functions.translateAddr (.Virtaddr v) t s = .ok (.Ok (.Physaddr v, ())) s :=
  h.translateAddr_bare t v (by rw [effPrivA_data t ht]; exact hb)

theorem Rel.sailXlat_bare (h : Rel a s) (hb : XlatBare a) (t : AccessType Unit) (ht : t ≠ .InstructionFetch ())
    (v : BitVec 64) : sailXlat s v t = .Ok v := by
  simp only [sailXlat, h.xlat_bare hb t ht v]

theorem Rel.sailFill_bare (h : Rel a s) (hb : XlatBare a) (t : AccessType Unit) (ht : t ≠ .InstructionFetch ())
    (v : BitVec 64) : sailFill s v t = s := by
  simp only [sailFill, stateOf, h.xlat_bare hb t ht v]

/-! ## The accesses the simulation covers -/

/-- An access in RAM outside the windows (`MemOK`) or a 4-byte access in HTIF's window (`HtifOK`), in `ISem`'s
argument order. -/
def memOK64 (a : Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop := MemOK a x n ∨ HtifOK a x n

/-- The reads the simulation covers: a translation the bridge covers (`XlatW`: Bare, or Sv39 with the walk in RAM),
and at the physical address it gives, the bytes `MemOK` or a 4-byte access in HTIF's window. -/
def memOKR64 (a : Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop :=
  XlatW a x .Read ∧ ∀ pa, Arch_Model.xlatPA a x .Read = .Ok pa → memOK64 a n pa

/-- The writes the simulation covers: a translation the bridge covers, and at the physical address it gives, the
bytes `MemOK` or a 4-byte access in HTIF's window (or no byte: SC's check that its address translates). -/
def memOKW64 (a : Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop :=
  XlatW a x .Write ∧ (n = 0 ∨ ∀ pa, Arch_Model.xlatPA a x .Write = .Ok pa → memOK64 a n pa)

/-- The reads in RAM alone (an AMO's: its fix-up needs no fault): the translation for a read succeeds and the bytes at
the physical address it gives are in RAM outside the windows. -/
def memRAMR64 (a : Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop :=
  ∃ pa, Arch_Model.xlatPA a x .Read = .Ok pa ∧ MemOK a pa n

/-- The writes in RAM alone, or of no byte: the translation for a write succeeds, and the bytes at its physical address
are in RAM outside the windows. -/
def memRAMW64 (a : Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop :=
  ∃ pa, Arch_Model.xlatPA a x .Write = .Ok pa ∧ (n = 0 ∨ MemOK a pa n)

/-- The CSRs the terms read at a literal number: `mstatus` (WFI's TW, SRET's TSR, SFENCE.VMA's TVM), `misa` (the jumps'
C test, S and U enabled), `sepc` (SRET's return), `menvcfg` and `senvcfg` (FIOM), and the reservation's two numbers
(SC). -/
def csrRd64 (c : BitVec 12) : Bool :=
  c == 0x300#12 || c == 0x301#12 || c == resValidCsr || c == resAddrCsr || c == 0x141#12 || c == 0x30A#12 ||
    c == 0x10A#12

/-- The effect numbers the terms write at (`ISemIface.lean`). -/
def csrWr64 (c : BitVec 12) : Bool :=
  c == resValidCsr || c == resAddrCsr || c == xlatRCsr || c == xlatRWCsr || c == resChkCsr || c == sretCsr ||
    c == sfenceCsr

/-- The guard on the effect writes: the ones that translate (the reservation's address, the TLB fills, SC's check)
where the bridge covers the translation (`XlatW`). -/
def wok64 (a : Arch_Model.Machine) (c : BitVec 12) (v : BitVec 64) : Prop :=
  ((c = resAddrCsr ∨ c = xlatRCsr) → XlatW a v .Read) ∧ (c = xlatRWCsr → XlatW a v .ReadWrite) ∧
    (c = resChkCsr → XlatW a v .Write)

/-- Where data translation is Bare, the bridge covers it. -/
theorem XlatW_of_bare (hb : XlatBare a) (v : BitVec 64) (ac : Arch_Model.AccessType) (hac : ac ≠ .InstructionFetch) :
    XlatW a v ac := by
  intro hm
  have e : Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv =
      Arch_Model.effectivePrivilege .Read a.csr.mstatus a.priv := by
    cases ac <;> first | rfl | exact absurd rfl hac
  rw [e, show Arch_Model.translationMode a _ = .Bare from hb] at hm
  cases hm

/-- Sail's translation of a data access the bridge covers: `Arch_Model`'s physical address or fault. -/
theorem Rel.sailXlat_gen (h : Rel a s) (ac : Arch_Model.AccessType) (v : BitVec 64) (hw : XlatW a v ac) :
    sailXlat s v (accToSail ac) =
      match Arch_Model.xlatPA a v ac with | .Ok pa => .Ok pa | .Err e => .Err (excToSail e) := by
  simp only [sailXlat, h.translateAddr_eq ac v hw, Arch_Model.xlatPA]
  cases (Arch_Model.translateAddr a v ac).1 <;> rfl

theorem arch_xlatPA_bare (hb : XlatBare a) (v : BitVec 64) (ac : Arch_Model.AccessType)
    (hac : ac ≠ .InstructionFetch) : Arch_Model.xlatPA a v ac = .Ok v := by
  simp only [Arch_Model.xlatPA, arch_xlat_bare hb v ac hac]

theorem arch_xlatFill_bare (hb : XlatBare a) (v : BitVec 64) (ac : Arch_Model.AccessType)
    (hac : ac ≠ .InstructionFetch) : Arch_Model.xlatFill a v ac = a := by
  simp only [Arch_Model.xlatFill, arch_xlat_bare hb v ac hac]

/-- `Arch_Model`'s read of an access in RAM: the bytes at its physical address. -/
theorem arch_rdMem {n : Nat} {x pa : BitVec 64} (hp : Arch_Model.xlatPA a x .Read = .Ok pa) (hm : MemOK a pa n) :
    archIface.rdMem a n x = .ok (Arch_Model.readBytes a.mem n pa.toNat) := by
  show archRdMem a n x = _
  simp only [archRdMem, hp, Arch_Model.mem_read, Arch_Model.checked_mem_read,
    hm.mmio_r, hm.phys, Arch_Model.phys_mem_read, Arch_Model.read_ram, Bool.false_eq_true, ite_false, ite_true]

/-- `Arch_Model`'s write of an access the simulation covers: its bytes written. -/
theorem arch_wrMem {n : Nat} {x : BitVec 64} (hb : XlatBare a) (hm : MemOK a x n) (v : BitVec (8 * n)) :
    archIface.wrMem a n x v = (none, { a with mem := Arch_Model.writeBytes a.mem x.toNat n v }) := by
  show archWrMem a n x v = _
  have hn : (n == 0) = false := by have := hm.pos; simp; omega
  simp only [archWrMem, arch_xlat_bare hb x .Write (by decide), hn, Bool.false_eq_true, ite_false,
    Arch_Model.mem_write_value, Arch_Model.checked_mem_write, hm.mmio_w, hm.phys, Arch_Model.write_ram, ite_true]

theorem Rel.sail_rdMem (h : Rel a s) {n : Nat} {x : BitVec 64} (hb : XlatBare a) (hm : MemOK a x n) :
    sailIface64.rdMem s n x = .ok (Arch_Model.readBytes a.mem n x.toNat) := by
  show sailRdMem s n x = _
  simp only [sailRdMem, h.sailXlat_bare hb (AccessType.Read Data) read_ne_fetch,
    h.mem_read (AccessType.Read Data) x n hm.mmio_r hm.phys hm.ram]

theorem Rel.sail_wrMem (h : Rel a s) {n : Nat} {x : BitVec 64} (hb : XlatBare a) (hm : MemOK a x n)
    (v : BitVec (8 * n)) :
    sailIface64.wrMem s n x v = (none, sailWrite s x.toNat n (fun i => v.extractLsb' (8 * i) 8)) := by
  show sailWrMem s n x v = _
  have hn : (n == 0) = false := by have := hm.pos; simp; omega
  simp only [sailWrMem, h.xlat_bare hb (AccessType.Write Data) write_ne_fetch, hn, Bool.false_eq_true, ite_false,
    h.mem_write_value x n v hm.mmio_w hm.phys]

/-- A 4-byte read in HTIF's window where translation is Bare: Sail's is `Arch_Model`'s (the device's). -/
theorem Rel.sail_rdMem_htif (h : Rel a s) (hb : XlatBare a) {n : Nat} {x : BitVec 64} (hm : HtifOK a x n) :
    sailIface64.rdMem s n x = archIface.rdMem a n x := by
  obtain rfl := hm.w4
  show sailRdMem s 4 x = archRdMem a 4 x
  simp only [sailRdMem, archRdMem, h.sailXlat_bare hb (AccessType.Read Data) read_ne_fetch,
    arch_xlatPA_bare hb x .Read (by decide), h.mem_read_htif hm, arch_mem_read_htif hm]
  cases Arch_Model.mmio_read a .Read x 4 <;> simp [resultToSail, excOfSail_excToSail]

/-- A 4-byte write in HTIF's window where translation is Bare: Sail's is `Arch_Model`'s (the device's), `Rel` kept. -/
theorem Rel.sail_wrMem_htif (h : Rel a s) (hb : XlatBare a) {n : Nat} {x : BitVec 64} (hm : HtifOK a x n)
    (v : BitVec (8 * n)) :
    (sailIface64.wrMem s n x v).1 = (archIface.wrMem a n x v).1 ∧
      Rel (archIface.wrMem a n x v).2 (sailIface64.wrMem s n x v).2 := by
  obtain rfl := hm.w4
  obtain ⟨s', e, hr⟩ := h.mem_write_value_htif hm v
  show (sailWrMem s 4 x v).1 = (archWrMem a 4 x v).1 ∧ Rel (archWrMem a 4 x v).2 (sailWrMem s 4 x v).2
  have h40 : ((4 : Nat) == 0) = false := rfl
  simp only [sailWrMem, archWrMem, h.xlat_bare hb (AccessType.Write Data) write_ne_fetch,
    arch_xlat_bare hb x .Write (by decide), h40, Bool.false_eq_true, ite_false, arch_mem_write_htif hm, e]
  rcases hw : Arch_Model.mmio_write a x 4 v with ⟨r, m'⟩
  rw [hw] at hr
  cases r <;> simp [resultToSail, excOfSail_excToSail, hr]

/-- **A read the simulation covers**: Sail's (translation, then the physical read) is `Arch_Model`'s. -/
theorem Rel.sail_rdMem_gen (h : Rel a s) {n : Nat} {x : BitVec 64} (hm : memOKR64 a n x) :
    sailIface64.rdMem s n x = archIface.rdMem a n x := by
  show sailRdMem s n x = archRdMem a n x
  have hx := h.sailXlat_gen .Read x hm.1
  simp only [accToSail] at hx
  simp only [sailRdMem, archRdMem, hx]
  cases hp : Arch_Model.xlatPA a x .Read with
  | Err e => simp [excOfSail_excToSail]
  | Ok pa =>
    rcases hm.2 pa hp with hmo | hmo
    · simp only [h.mem_read (AccessType.Read Data) pa n hmo.mmio_r hmo.phys hmo.ram, arch_mem_read_ram hmo]
    · obtain rfl := hmo.w4
      simp only [h.mem_read_htif hmo, arch_mem_read_htif hmo]
      cases Arch_Model.mmio_read a .Read pa 4 <;> simp [resultToSail, excOfSail_excToSail]

theorem HtifOK.congr_mhc {m m' : Arch_Model.Machine} (h : SameMHC m m') {x : BitVec 64} {n : Nat} (hm : HtifOK m x n) :
    HtifOK m' x n := by
  refine ⟨hm.w4, hm.clint, ?_⟩
  have := hm.htif
  unfold Arch_Model.within_htif_writable at this ⊢
  rw [h.htif]; exact this

/-- **A write the simulation covers**: Sail's (translation with its TLB fill, then the physical write) is
`Arch_Model`'s, `Rel` kept. -/
theorem Rel.sail_wrMem_gen (h : Rel a s) {n : Nat} {x : BitVec 64} (hm : memOKW64 a n x) (v : BitVec (8 * n)) :
    (sailIface64.wrMem s n x v).1 = (archIface.wrMem a n x v).1 ∧
      Rel (archIface.wrMem a n x v).2 (sailIface64.wrMem s n x v).2 := by
  show (sailWrMem s n x v).1 = (archWrMem a n x v).1 ∧ Rel (archWrMem a n x v).2 (sailWrMem s n x v).2
  have E := h.translateAddr_eq .Write x hm.1
  obtain ⟨hfill, hrel⟩ := h.fill .Write x hm.1
  rw [hfill] at hrel
  simp only [accToSail] at E
  obtain ⟨t, ht⟩ := translateAddr_frame a x .Write
  have hsame : SameMHC a (Arch_Model.translateAddr a x .Write).2 := by rw [ht]; exact ⟨rfl, rfl, rfl⟩
  have hpa : ∀ pa, (Arch_Model.translateAddr a x .Write).1 = .Ok pa → n = 0 ∨ memOK64 a n pa := by
    intro pa hp
    rcases hm.2 with h0 | hm2
    · exact Or.inl h0
    · exact Or.inr (hm2 pa hp)
  simp only [sailWrMem, archWrMem, E]
  generalize (Arch_Model.translateAddr a x .Write) = X at hrel hsame hpa ⊢
  obtain ⟨r, m1⟩ := X
  cases r with
  | Err e => exact ⟨by simp [xaToSail, excOfSail_excToSail], hrel⟩
  | Ok pa =>
    simp only [xaToSail]
    by_cases hn : n = 0
    · subst hn; exact ⟨rfl, hrel⟩
    · have hn' : (n == 0) = false := by simp [hn]
      simp only [hn', Bool.false_eq_true, ite_false]
      rcases hpa pa rfl with h0 | hmo
      · exact absurd h0 hn
      rcases hmo with hmo | hmo
      · have hmo' := hmo.congr_mhc hsame
        simp only [hrel.mem_write_value pa n v hmo'.mmio_w hmo'.phys, Arch_Model.mem_write_value,
          Arch_Model.checked_mem_write, hmo'.mmio_w, hmo'.phys, Arch_Model.write_ram, Bool.false_eq_true, ite_false,
          ite_true]
        exact ⟨trivial, hrel.writeBytes pa.toNat n v⟩
      · have hmo' := hmo.congr_mhc hsame
        obtain rfl := hmo'.w4
        obtain ⟨s', e, hr⟩ := hrel.mem_write_value_htif hmo' v
        simp only [e, arch_mem_write_htif hmo']
        rcases hw : Arch_Model.mmio_write m1 pa 4 v with ⟨r, m'⟩
        rw [hw] at hr
        cases r <;> simp [resultToSail, excOfSail_excToSail, hr]

/-! ## The CSR accesses under `Rel` -/

theorem Rel.sail_rdCsr_lit (h : Rel a s) {c : BitVec 12} (hc : csrRd64 c = true) :
    sailIface64.rdCsr s c = archIface.rdCsr a c := by
  simp only [csrRd64, Bool.or_eq_true, beq_iff_eq] at hc
  rcases hc with (((((rfl | rfl) | rfl) | rfl) | rfl) | rfl) | rfl
  · show sailRdCsr s 0x300#12 = archRdCsr a 0x300#12
    rw [h.rdCsrIface (by decide)]; rfl
  · show sailRdCsr s 0x301#12 = archRdCsr a 0x301#12
    rw [h.rdCsrIface (by decide)]; rfl
  · show sailRdCsr s resValidCsr = archRdCsr a resValidCsr
    simp only [sailRdCsr, archRdCsr, beq_self_eq_true, ite_true,
      readOr_of_ok (h.readReg .lift_reservation_valid _ rfl)]
  · show sailRdCsr s resAddrCsr = archRdCsr a resAddrCsr
    simp only [sailRdCsr, archRdCsr, beq_self_eq_true, ite_true, resValidCsr, resAddrCsr]
    exact readOr_of_ok (h.readReg .lift_reservation _ rfl)
  · show sailRdCsr s 0x141#12 = archRdCsr a 0x141#12
    rw [h.rdCsrIface (by decide)]; rfl
  · show sailRdCsr s 0x30A#12 = archRdCsr a 0x30A#12
    rw [h.rdCsrIface (by decide)]; rfl
  · show sailRdCsr s 0x10A#12 = archRdCsr a 0x10A#12
    rw [h.rdCsrIface (by decide)]; rfl

/-- The effect writes under `Rel` (the translating ones where the bridge covers the translation, `XlatW`). -/
theorem Rel.sail_wrCsr_lit (h : Rel a s) {c : BitVec 12} (hc : csrWr64 c = true) (v : BitVec 64)
    (hg : wok64 a c v) : Rel (archIface.wrCsr a c v) (sailIface64.wrCsr s c v) := by
  simp only [csrWr64, Bool.or_eq_true, beq_iff_eq] at hc
  rcases hc with (((((rfl | rfl) | rfl) | rfl) | rfl) | rfl) | rfl
  · show Rel (archWrCsr a resValidCsr v) (sailWrCsr s resValidCsr v)
    simp only [archWrCsr, sailWrCsr, beq_self_eq_true, ite_true]
    exact h.setResValid _
  · have hb := hg.1 (Or.inl rfl)
    have hx := h.sailXlat_gen .Read v hb
    simp only [accToSail] at hx
    show Rel (archWrCsr a resAddrCsr v) (sailWrCsr s resAddrCsr v)
    simp only [archWrCsr, sailWrCsr, resValidCsr, resAddrCsr, BitVec.reduceBEq, Bool.false_eq_true, ite_false,
      ite_true, hx]
    cases Arch_Model.xlatPA a v .Read <;> exact h.setResAddr _
  · have hb := hg.1 (Or.inr rfl)
    show Rel (archWrCsr a xlatRCsr v) (sailWrCsr s xlatRCsr v)
    simp only [archWrCsr, sailWrCsr, resValidCsr, resAddrCsr, xlatRCsr, BitVec.reduceBEq, Bool.false_eq_true,
      ite_false, ite_true]
    exact (h.fill .Read v hb).2
  · have hb := hg.2.1 rfl
    show Rel (archWrCsr a xlatRWCsr v) (sailWrCsr s xlatRWCsr v)
    simp only [archWrCsr, sailWrCsr, resValidCsr, resAddrCsr, xlatRCsr, xlatRWCsr, BitVec.reduceBEq,
      Bool.false_eq_true, ite_false, ite_true]
    exact (h.fill .ReadWrite v hb).2
  · have hb := hg.2.2 rfl
    have hx := h.sailXlat_gen .Write v hb
    simp only [accToSail] at hx
    show Rel (archWrCsr a resChkCsr v) (sailWrCsr s resChkCsr v)
    simp only [archWrCsr, sailWrCsr, resValidCsr, resAddrCsr, xlatRCsr, xlatRWCsr, resChkCsr, BitVec.reduceBEq,
      Bool.false_eq_true, ite_false, ite_true, hx,
      readOr_of_ok (h.readReg .lift_reservation_valid _ rfl), readOr_of_ok (h.readReg .lift_reservation _ rfl)]
    cases Arch_Model.xlatPA a v .Write <;> exact h.setResValid _
  · show Rel (archWrCsr a sretCsr v) (sailWrCsr s sretCsr v)
    obtain ⟨s', e, hr⟩ := h.exception_handler_sret
    simp only [archWrCsr, sailWrCsr, resValidCsr, resAddrCsr, xlatRCsr, xlatRWCsr, resChkCsr, sretCsr,
      BitVec.reduceBEq, Bool.false_eq_true, ite_false, ite_true, stateOf, e]
    exact hr
  · show Rel (archWrCsr a sfenceCsr v) (sailWrCsr s sfenceCsr v)
    simp only [archWrCsr, sailWrCsr, resValidCsr, resAddrCsr, xlatRCsr, xlatRWCsr, resChkCsr, sretCsr, sfenceCsr,
      BitVec.reduceBEq, Bool.false_eq_true, ite_false, ite_true, stateOf, h.flush_TLB]
    exact h.flushRel _ _

theorem Rel.sail_rdCsr_chk (h : Rel a s) {c : BitVec 12} {w : Bool} (hc : archIface.csrOK a c w = true) :
    sailIface64.rdCsr s c = archIface.rdCsr a c := by
  have hm := check_CSR_mem hc
  obtain ⟨hv, ha, hx, -⟩ := csrAcc64_not_eff hm
  show sailRdCsr s c = archRdCsr a c
  rw [h.rdCsrIface hm]
  simp only [archRdCsr, hv, ha, hx, Bool.false_eq_true, ite_false]

theorem Rel.sail_wrCsr_chk (h : Rel a s) {c : BitVec 12} (hc : archIface.csrOK a c true = true) (v : BitVec 64) :
    Rel (archIface.wrCsr a c v) (sailIface64.wrCsr s c v) := by
  have hm := check_CSR_write_mem hc
  obtain ⟨hv, ha, -, h1, h2, h3, h4, h5⟩ := csrAcc64_not_eff (csrWritable64_acc hm)
  show Rel (archWrCsr a c v) (sailWrCsr s c v)
  have := (h.wrCsrIface hm v).2
  simp only [archWrCsr, hv, ha, h1, h2, h3, h4, h5, Bool.false_eq_true, ite_false]
  exact this

/-- MRET's return under `Rel`: Sail's interface runs the same handler (at the privilege and pc `Rel` gives). -/
theorem Rel.sail_xret (h : Rel a s) :
    (sailIface64.xret s).1 = (archIface.xret a).1 ∧ Rel (archIface.xret a).2 (sailIface64.xret s).2 := by
  obtain ⟨s', e, hr⟩ := h.exception_handler_mret
  have hx : sailIface64.xret s = ((Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).1, s') := by
    simp only [sailIface64, sail_bind_apply, h.readReg .cur_privilege _ rfl, h.readReg .PC _ rfl, e]
  rw [hx]
  exact ⟨rfl, hr⟩

/-! ## The simulation -/

/-- **`Rel` is a simulation between `Arch_Model`'s interface and Sail's** (route 1's RV32 `sailSim` at RV64, with S,
U and Sv39): reads agree and writes keep `Rel`; memory where the bridge covers the translation (`XlatW`) and the access
at its physical address is `MemOK` or in HTIF's window; the effect writes, the translating ones where `XlatW` holds; the CSRs at the literal numbers and where
`Arch_Model`'s check passes; the privilege, the check and MRET's return everywhere. -/
theorem sailSimG64 : SimG archIface sailIface64 Rel memOKR64 memOKW64 csrRd64 csrWr64 wok64 where
  pc h := h.sailPc_eq
  npc h := h.sailNpc_eq
  rdReg r h := h.sailRdReg_eq r
  rdCsr c h hc := h.sail_rdCsr_lit hc
  setPc v h := h.setNextPC v
  wrReg r v h := by
    show Rel (Arch_Model.wX_bits _ r v) (sailIface64.wrReg _ r v)
    rw [sailIface64_wrReg_eq]
    exact h.wX r v
  wrCsr c v h hc hg := h.sail_wrCsr_lit hc v hg
  rdMem n x h hm := h.sail_rdMem_gen hm
  wrMem n x v h hm := h.sail_wrMem_gen hm v
  priv h := by
    show (Arch_Model.privLevel_to_bits (sailPriv _)).setWidth 64 = (Arch_Model.privLevel_to_bits _).setWidth 64
    rw [h.sailPriv_eq]
  csrOK c w h := by
    show sailCheck _ c (sailPriv _) w = Arch_Model.check_CSR _ c _ w
    rw [h.sailPriv_eq, h.checkIface]
  rdCsrChk c w h hc := h.sail_rdCsr_chk hc
  wrCsrChk c v h hc := h.sail_wrCsr_chk hc v
  xret h := h.sail_xret

/-- **The simulation theorem for RV64** (route 1's RV32 `sail_sim`, once for every term): from `Rel a s`, a term that
reads at a literal CSR number only `csrRd64`'s and writes at one only `csrWr64`'s (`csrsIn`), and whose every access on
`Arch_Model`'s run is covered (a translation `XlatW` covers, the bytes at its physical address `MemOK` or in HTIF's
window), every translating effect write is where `XlatW` holds, and every CSR access at a computed number passes `Arch_Model`'s check or is at an effect number
(`AccessOKG`), run on `Arch_Model`'s machine and on Sail's state, ends with the same outcome in states related by
`Rel`. -/
theorem sail_sim64 (h : Rel a s) {Γ : List Ty} (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (env : Env Γ)
    (hc : t.csrsIn csrRd64 csrWr64 = true) (hok : t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a env a) :
    (t.run sailIface64 env s).1 = (t.run archIface env a).1 ∧ Rel (t.run archIface env a).2 (t.run sailIface64 env s).2 :=
  Stmt.run_simG sailSimG64 t env h hc hok

/-- The same in the form of the results: Sail's run of the term (`sailRun64`) returns `Arch_Model`'s result
(`archRun`) as Sail's, in a state related to `Arch_Model`'s. -/
theorem sail_sim64_run (h : Rel a s) {Γ : List Ty} (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (env : Env Γ)
    (hc : t.csrsIn csrRd64 csrWr64 = true) (hok : t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a env a) :
    sailRun64 t env s = .ok (resToSail (archRun t env a).1) (t.run sailIface64 env s).2 ∧
      Rel (archRun t env a).2 (t.run sailIface64 env s).2 := by
  obtain ⟨h1, h2⟩ := sail_sim64 h t env hc hok
  refine ⟨?_, h2⟩
  simp only [sailRun64, sailRes, archRun, h1]

end LIFTRV64Sail.Sail_Bridge
