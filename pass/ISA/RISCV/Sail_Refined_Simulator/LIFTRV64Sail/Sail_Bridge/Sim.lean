/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the simulation between `Arch_Model`'s interface and Sail's

Route 1's RV32 `sailSim` (`LIFTRVSail/Sail_Bridge/ISemSail.lean`) at RV64. `Rel` (`Rel.lean`) is a simulation between
`Arch_Model`'s `ISem` interface `archIface` (`ISemIface.lean`) and Sail's `sailIface64` (`Iface.lean`), operation by
operation (`sailSim64`, the shared structure `LIFT.ISem.Sim`):
- the pc, `nextPC`, the registers, the privilege, the CSR access check: Sail's reads under `Rel` give `Arch_Model`'s
  (`Rel.sailPc_eq`, `Rel.sailRdReg_eq`, `Rel.sailPriv_eq`, `Rel.checkIface`);
- the CSRs read at a literal number (`csrRd64`: `mstatus`, `misa`, the reservation's two numbers) and written at one
  (`csrWr64`: the reservation's two numbers), and the CSRs read and written where `Arch_Model`'s check passes
  (`Rel.rdCsrIface`, `Rel.wrCsrIface`);
- memory where `memOK64` accepts the access (`MemOK`: its bytes in RAM, outside the CLINT and the HTIF window): Sail's
  physical read and write (`Rel.mem_read`, `Rel.mem_write_value`) are `Arch_Model`'s, `Rel` kept (`Rel.writeBytes`);
- MRET's trap return (`Rel.exception_handler_mret`).
Sail's interface reads and writes memory at a physical address, with no translation, so the simulation holds in User
mode too.

**The simulation theorem with the reservation** (`Stmt.run_simX`). LR and SC write the reservation through `wrcsr`
at the constant numbers `resAddrCsr` and `resValidCsr` (`ISemIface.lean`), which `Arch_Model`'s access check refuses,
so the shared `Stmt.AccessOK` does not hold of their terms. `Stmt.AccessOKX` accepts a `rdcsr` or `wrcsr` also where
the simulation's literal sets (`rdC`, `wrC`) accept the number, and `Stmt.exec_simX` is the shared `Stmt.exec_sim`
(`pass/ISA/Shared/LIFT/ISemSim.lean`) with that predicate, proved the same way (by induction on `Stmt`).

Built by lake only: it imports the Sail model.
-/
import LIFT.ISemSim
import LIFTRV64Sail.Sail_Bridge.PrimRel

set_option linter.unusedSimpArgs false

namespace LIFT.ISem

/-! ## The simulation theorem, with CSR accesses at accepted constant numbers -/

/-- `Stmt.AccessOK` (`ISemSim.lean`), where a CSR read or write at a computed number is accepted also when the
number is one `rdC` (for a read) or `wrC` (for a write) accepts. -/
def Stmt.AccessOKX {S : Sig} {C σ : Type} (I : Iface S C σ) (ok : σ → Nat → BitVec S.xlen → Prop)
    (rdC wrC : BitVec S.cw → Bool) (s0 : σ) :
    {Γ : List Ty} → Env Γ → Stmt S C Γ → σ → Prop
  | _, _, .ret, _ => True
  | _, _, .trap _ _, _ => True
  | _, env, .wreg r v k, s => k.AccessOKX I ok rdC wrC s0 env (I.wrReg s (r.eval I env s0) (v.eval I env s0))
  | _, env, .setpc v k, s => k.AccessOKX I ok rdC wrC s0 env (I.setPc s (v.eval I env s0))
  | _, env, .wcsr c v k, s => k.AccessOKX I ok rdC wrC s0 env (I.wrCsr s c (v.eval I env s0))
  | _, env, .ite c a b, s =>
    if (c.eval I env s0 : Bool) then a.AccessOKX I ok rdC wrC s0 env s else b.AccessOKX I ok rdC wrC s0 env s
  | _, env, .load n a k, s =>
    ok s n (a.eval I env s0) ∧
      ∀ v, I.rdMem s n (a.eval I env s0) = .ok v → k.AccessOKX I ok rdC wrC s0 (.cons v env) s
  | _, env, .store n a v k, s =>
    ok s n (a.eval I env s0) ∧
      ∀ s', I.wrMem s n (a.eval I env s0) (v.eval I env s0) = (none, s') → k.AccessOKX I ok rdC wrC s0 env s'
  | _, env, .rdcsr c k, s =>
    ((∃ w, I.csrOK s (c.eval I env s0) w = true) ∨ rdC (c.eval I env s0) = true) ∧
      k.AccessOKX I ok rdC wrC s0 (.cons (I.rdCsr s (c.eval I env s0)) env) s
  | _, env, .wrcsr c v k, s =>
    (I.csrOK s (c.eval I env s0) true = true ∨ wrC (c.eval I env s0) = true) ∧
      k.AccessOKX I ok rdC wrC s0 env (I.wrCsr s (c.eval I env s0) (v.eval I env s0))
  | _, env, .xret k, s => k.AccessOKX I ok rdC wrC s0 (.cons (I.xret s).1 env) (I.xret s).2
  | _, _, .illegal, _ => True
  | _, _, .wait, _ => True
  | _, _, .trapAt _ _, _ => True

section
variable {S : Sig} {C σ₁ σ₂ : Type} {I₁ : Iface S C σ₁} {I₂ : Iface S C σ₂} {R : σ₁ → σ₂ → Prop}
  {ok : σ₁ → Nat → BitVec S.xlen → Prop} {rdC wrC : BitVec S.cw → Bool}

/-- **The simulation theorem** (the shared `Stmt.exec_sim`), with `Stmt.AccessOKX`. -/
theorem Stmt.exec_simX (hS : Sim I₁ I₂ R ok rdC wrC) {a0 : σ₁} {s0 : σ₂} (h0 : R a0 s0) :
    ∀ {Γ : List Ty} (env : Env Γ) (t : Stmt S C Γ) (a : σ₁) (s : σ₂), R a s → t.csrsIn rdC wrC = true →
      t.AccessOKX I₁ ok rdC wrC a0 env a →
      (t.exec I₂ s0 env s).1 = (t.exec I₁ a0 env a).1 ∧ R (t.exec I₁ a0 env a).2 (t.exec I₂ s0 env s).2
  | _, _, .ret, _, _, h, _, _ => ⟨rfl, h⟩
  | _, env, .trap c v, _, _, h, hc, _ => by
    simp only [Stmt.csrsIn] at hc
    refine ⟨?_, h⟩
    simp only [Stmt.exec, Expr.eval_sim hS h0 env v hc]
  | _, env, .wreg r v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env r hc.1.1, Expr.eval_sim hS h0 env v hc.1.2]
    exact Stmt.exec_simX hS h0 env k _ _ (hS.wrReg _ _ h) hc.2 hok
  | _, env, .setpc v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env v hc.1]
    exact Stmt.exec_simX hS h0 env k _ _ (hS.setPc _ h) hc.2 hok
  | _, env, .wcsr c v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env v hc.1.2]
    exact Stmt.exec_simX hS h0 env k _ _ (hS.wrCsr _ _ h hc.1.1) hc.2 hok
  | _, env, .ite c x y, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env c hc.1.1]
    split
    · next hcv =>
      simp only [hcv, ↓reduceIte] at hok
      exact Stmt.exec_simX hS h0 env x a s h hc.1.2 hok
    · next hcv =>
      simp only [hcv, Bool.false_eq_true, ↓reduceIte] at hok
      exact Stmt.exec_simX hS h0 env y a s h hc.2 hok
  | _, env, .load n x k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env x hc.1, hS.rdMem n _ h hok.1]
    split
    · next v hv => exact Stmt.exec_simX hS h0 (.cons v env) k a s h hc.2 (hok.2 v hv)
    · exact ⟨rfl, h⟩
  | _, env, .store n x v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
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
        | none => exact Stmt.exec_simX hS h0 env k a₁ s₂ h2 hc.2 (hok2 a₁ rfl)
        | some e => exact ⟨rfl, h2⟩
  | _, env, .rdcsr c k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
    obtain ⟨hw, hk⟩ := hok
    have hrd : I₂.rdCsr s (c.eval I₁ env a0) = I₁.rdCsr a (c.eval I₁ env a0) := by
      rcases hw with ⟨w, hw⟩ | hw
      · exact hS.rdCsrChk _ w h hw
      · exact hS.rdCsr _ h hw
    simp only [Stmt.exec, Expr.eval_sim hS h0 env c hc.1, hrd]
    exact Stmt.exec_simX hS h0 _ k a s h hc.2 hk
  | _, env, .wrcsr c v k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn, Bool.and_eq_true] at hc
    simp only [Stmt.AccessOKX] at hok
    simp only [Stmt.exec, Expr.eval_sim hS h0 env c hc.1.1, Expr.eval_sim hS h0 env v hc.1.2]
    have hr : R (I₁.wrCsr a (c.eval I₁ env a0) (v.eval I₁ env a0)) (I₂.wrCsr s (c.eval I₁ env a0) (v.eval I₁ env a0)) := by
      rcases hok.1 with hw | hw
      · exact hS.wrCsrChk _ _ h hw
      · exact hS.wrCsr _ _ h hw
    exact Stmt.exec_simX hS h0 env k _ _ hr hc.2 hok.2
  | _, env, .xret k, a, s, h, hc, hok => by
    simp only [Stmt.csrsIn] at hc
    simp only [Stmt.AccessOKX] at hok
    obtain ⟨h1, h2⟩ := hS.xret h
    simp only [Stmt.exec, h1]
    exact Stmt.exec_simX hS h0 _ k _ _ h2 hc hok
  | _, _, .illegal, _, _, h, _, _ => ⟨rfl, h⟩
  | _, _, .wait, _, _, h, _, _ => ⟨rfl, h⟩
  | _, env, .trapAt c x, _, _, h, hc, _ => by
    simp only [Stmt.csrsIn] at hc
    refine ⟨?_, h⟩
    simp only [Stmt.exec, Expr.eval_sim hS h0 env x hc]

/-- **The simulation theorem, for a whole instruction** (the shared `Stmt.run_sim`), with `Stmt.AccessOKX`. -/
theorem Stmt.run_simX (hS : Sim I₁ I₂ R ok rdC wrC) {Γ : List Ty} (t : Stmt S C Γ) (env : Env Γ)
    {a : σ₁} {s : σ₂} (h : R a s) (hc : t.csrsIn rdC wrC = true) (hok : t.AccessOKX I₁ ok rdC wrC a env a) :
    (t.run I₂ env s).1 = (t.run I₁ env a).1 ∧ R (t.run I₁ env a).2 (t.run I₂ env s).2 :=
  Stmt.exec_simX hS h env t a s h hc hok

end

end LIFT.ISem

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (archIface archRdCsr archWrCsr resValidCsr resAddrCsr isemSig64 archRun toResult)

/-! ## The accesses the simulation covers -/

variable {a : Arch_Model.Machine} {s : St}

/-- An access of `n` bytes at `x` to RAM outside the CLINT and the HTIF window (aligned or not: Sail's physical access
does not test the alignment; the terms trap on a misaligned address before they access). -/
structure MemOK (a : Arch_Model.Machine) (x : BitVec 64) (n : Nat) : Prop where
  pos : 0 < n
  ram : ∀ k, k < n → inRAM (x.toNat + k)
  mmio_r : Arch_Model.within_mmio_readable a x n = false
  mmio_w : Arch_Model.within_mmio_writable a x n = false

/-- The accesses the simulation covers (`MemOK`), in `ISem`'s argument order. -/
def memOK64 (a : Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop := MemOK a x n

/-- The CSRs the terms read at a literal number: `mstatus` (WFI's TW bit), `misa` (the jumps' C test), and the
reservation's two numbers (SC). -/
def csrRd64 (c : BitVec 12) : Bool := c == 0x300#12 || c == 0x301#12 || c == resValidCsr || c == resAddrCsr

/-- The CSRs the terms write at an accepted constant number: the reservation's two (LR and SC, through `wrcsr`). -/
def csrWr64 (c : BitVec 12) : Bool := c == resValidCsr || c == resAddrCsr

theorem MemOK.phys {x : BitVec 64} {n : Nat} (hm : MemOK a x n) : Arch_Model.within_phys_mem x n = true :=
  phys_of_ram x n hm.pos hm.ram

/-- `Arch_Model`'s read of an access `MemOK` accepts: its bytes. -/
theorem arch_rdMem {n : Nat} {x : BitVec 64} (hm : MemOK a x n) :
    archIface.rdMem a n x = .ok (Arch_Model.readBytes a.mem n x.toNat) := by
  simp only [archIface, Arch_Model.mem_read, Arch_Model.checked_mem_read, hm.mmio_r, hm.phys,
    Arch_Model.phys_mem_read, Arch_Model.read_ram, Bool.false_eq_true, ite_false, ite_true]

/-- `Arch_Model`'s write of an access `MemOK` accepts: its bytes written. -/
theorem arch_wrMem {n : Nat} {x : BitVec 64} (hm : MemOK a x n) (v : BitVec (8 * n)) :
    archIface.wrMem a n x v = (none, { a with mem := Arch_Model.writeBytes a.mem x.toNat n v }) := by
  simp only [archIface, Arch_Model.mem_write_value, Arch_Model.checked_mem_write, hm.mmio_w, hm.phys,
    Arch_Model.write_ram, Bool.false_eq_true, ite_false, ite_true]

theorem Rel.sail_rdMem (h : Rel a s) {n : Nat} {x : BitVec 64} (hm : MemOK a x n) :
    sailIface64.rdMem s n x = .ok (Arch_Model.readBytes a.mem n x.toNat) := by
  simp only [sailIface64, h.mem_read (AccessType.Read Data) x n hm.mmio_r hm.phys hm.ram]

theorem Rel.sail_wrMem (h : Rel a s) {n : Nat} {x : BitVec 64} (hm : MemOK a x n) (v : BitVec (8 * n)) :
    sailIface64.wrMem s n x v = (none, sailWrite s x.toNat n (fun i => v.extractLsb' (8 * i) 8)) := by
  simp only [sailIface64, h.mem_write_value x n v hm.mmio_w hm.phys]

/-! ## The CSR accesses under `Rel` -/

theorem Rel.sail_rdCsr_lit (h : Rel a s) {c : BitVec 12} (hc : csrRd64 c = true) :
    sailIface64.rdCsr s c = archIface.rdCsr a c := by
  simp only [csrRd64, Bool.or_eq_true, beq_iff_eq] at hc
  rcases hc with ((rfl | rfl) | rfl) | rfl
  · show sailRdCsr s 0x300#12 = archRdCsr a 0x300#12
    rw [h.rdCsrIface (by decide)]
    simp only [archRdCsr, resValidCsr, resAddrCsr]; rfl
  · show sailRdCsr s 0x301#12 = archRdCsr a 0x301#12
    rw [h.rdCsrIface (by decide)]
    simp only [archRdCsr, resValidCsr, resAddrCsr]; rfl
  · show sailRdCsr s resValidCsr = archRdCsr a resValidCsr
    simp only [sailRdCsr, archRdCsr, beq_self_eq_true, ite_true,
      readOr_of_ok (h.readReg .lift_reservation_valid _ rfl)]
  · show sailRdCsr s resAddrCsr = archRdCsr a resAddrCsr
    simp only [sailRdCsr, archRdCsr, beq_self_eq_true, ite_true, resValidCsr, resAddrCsr]
    exact readOr_of_ok (h.readReg .lift_reservation _ rfl)

theorem Rel.sail_wrCsr_lit (h : Rel a s) {c : BitVec 12} (hc : csrWr64 c = true) (v : BitVec 64) :
    Rel (archIface.wrCsr a c v) (sailIface64.wrCsr s c v) := by
  simp only [csrWr64, Bool.or_eq_true, beq_iff_eq] at hc
  rcases hc with rfl | rfl
  · show Rel (archWrCsr a resValidCsr v) (sailWrCsr s resValidCsr v)
    simp only [archWrCsr, sailWrCsr, beq_self_eq_true, ite_true]
    exact h.setResValid _
  · show Rel (archWrCsr a resAddrCsr v) (sailWrCsr s resAddrCsr v)
    simp only [archWrCsr, sailWrCsr, beq_self_eq_true, ite_true, resValidCsr, resAddrCsr]
    exact h.setResAddr _

theorem Rel.sail_rdCsr_chk (h : Rel a s) {c : BitVec 12} {w : Bool} (hc : archIface.csrOK a c w = true) :
    sailIface64.rdCsr s c = archIface.rdCsr a c := by
  have hm := check_CSR_mem hc
  obtain ⟨hv, ha⟩ := csrAcc64_not_res hm
  show sailRdCsr s c = archRdCsr a c
  rw [h.rdCsrIface hm]
  simp only [archRdCsr, hv, ha, Bool.false_eq_true, ite_false]

theorem Rel.sail_wrCsr_chk (h : Rel a s) {c : BitVec 12} (hc : archIface.csrOK a c true = true) (v : BitVec 64) :
    Rel (archIface.wrCsr a c v) (sailIface64.wrCsr s c v) := by
  have hm := check_CSR_write_mem hc
  obtain ⟨hv, ha⟩ := csrAcc64_not_res (csrWritable64_acc hm)
  show Rel (archWrCsr a c v) (sailWrCsr s c v)
  have := (h.wrCsrIface hm v).2
  simp only [archWrCsr, hv, ha, Bool.false_eq_true, ite_false]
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

/-- **`Rel` is a simulation between `Arch_Model`'s interface and Sail's** (route 1's RV32 `sailSim` at RV64): reads
agree and writes keep `Rel`, memory where `memOK64` accepts the access, CSRs at the literal numbers `csrRd64` and
`csrWr64` and where `Arch_Model`'s check passes; the privilege, the check and MRET's return everywhere. -/
theorem sailSim64 : Sim archIface sailIface64 Rel memOK64 csrRd64 csrWr64 where
  pc h := h.sailPc_eq
  npc h := h.sailNpc_eq
  rdReg r h := h.sailRdReg_eq r
  rdCsr c h hc := h.sail_rdCsr_lit hc
  setPc v h := h.setNextPC v
  wrReg r v h := by
    show Rel (Arch_Model.wX_bits _ r v) (sailIface64.wrReg _ r v)
    rw [sailIface64_wrReg_eq]
    exact h.wX r v
  wrCsr c v h hc := h.sail_wrCsr_lit hc v
  rdMem n x h hm := (h.sail_rdMem hm).trans (arch_rdMem hm).symm
  wrMem n x v h hm := by
    rw [h.sail_wrMem hm, arch_wrMem hm]
    exact ⟨rfl, h.writeBytes x.toNat n v⟩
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
reads at a literal CSR number only `csrRd64`'s and writes at one only `csrWr64`'s (`csrsIn`), and whose every access
on `Arch_Model`'s run is `MemOK` and every CSR access at a computed number passes `Arch_Model`'s check or is at one of
the reservation's numbers (`AccessOKX`), run on `Arch_Model`'s machine and on Sail's state, ends with the same outcome
in states related by `Rel`. -/
theorem sail_sim64 (h : Rel a s) {Γ : List Ty} (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (env : Env Γ)
    (hc : t.csrsIn csrRd64 csrWr64 = true) (hok : t.AccessOKX archIface memOK64 csrRd64 csrWr64 a env a) :
    (t.run sailIface64 env s).1 = (t.run archIface env a).1 ∧ Rel (t.run archIface env a).2 (t.run sailIface64 env s).2 :=
  Stmt.run_simX sailSim64 t env h hc hok

/-- The same in the form of the results: Sail's run of the term (`sailRun64`) returns `Arch_Model`'s result
(`archRun`) as Sail's, in a state related to `Arch_Model`'s. -/
theorem sail_sim64_run (h : Rel a s) {Γ : List Ty} (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (env : Env Γ)
    (hc : t.csrsIn csrRd64 csrWr64 = true) (hok : t.AccessOKX archIface memOK64 csrRd64 csrWr64 a env a) :
    sailRun64 t env s = .ok (resToSail (archRun t env a).1) (t.run sailIface64 env s).2 ∧
      Rel (archRun t env a).2 (t.run sailIface64 env s).2 := by
  obtain ⟨h1, h2⟩ := sail_sim64 h t env hc hok
  refine ⟨?_, h2⟩
  simp only [sailRun64, sailRes, archRun, h1]

end LIFTRV64Sail.Sail_Bridge
