/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: what a step needs of an instruction besides `ExecRel`

The step (`Step.lean`) moves the pc to `nextPC` after the instruction (`tick_pc`), and `Rel`'s invariant needs the pc
even. This module proves, for every kind (`covered`), facts about `Arch_Model`'s side alone:
- **`nextPC` stays even** (`execute_nextPC_even`): the only statements that set it are a jump's `setpc`, after the
  alignment test (a target with bit 0 clear: a decoded offset is even and so is the pc, or JALR's `&&& ~1`), MRET's,
  at `align_pc mepc` (`xret_even`), and SRET's, at `sepc` read through `align_pc` (`sepc_even`). `Stmt.SetpcOK` says
  that every `setpc` a run reaches sets an even value and every `trapAt` traps from the privilege it names (per kind,
  as `AccessOKG`), and `exec_npc` carries the first through the run (the register, CSR and memory writes, the
  effects, the TLB fills and the trap return leave `nextPC` alone).
- **A trap result is a trap from the current privilege** (`execute_trap_ctl`, `execute_trap_priv`): `execute` returns
  `Trap` only with `CTL_TRAP` (ECALL), never with MRET's or SRET's control, which the step's handler would treat
  otherwise, and with the privilege of the machine after the instruction (ECALL changes nothing).
- **The decoders make only kinds** (`decode_ok`, `decodeC_ok`): every instruction `Arch_Model.ext_decode`
  and `Arch_Model.ext_decode_compressed` return is in a table (`covered`), and a decoded JAL's or branch's offset is
  even (`offsetEven`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Exec
import LIFTRV64Sail.Arch_Model.Step

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxRecDepth 4000
set_option maxHeartbeats 4000000

namespace LIFT.ISem

/-- Every pc a run of the term sets (`setpc`) satisfies `P`, and every `trapAt` it reaches satisfies `T` with the
state there, following the run on `I` as `Stmt.AccessOK` does. -/
def Stmt.SetpcOK {S : Sig} {C σ : Type} (I : Iface S C σ) (P : BitVec S.xlen → Prop) (T : C → σ → Prop) (s0 : σ) :
    {Γ : List Ty} → Env Γ → Stmt S C Γ → σ → Prop
  | _, env, .wreg r v k, s => k.SetpcOK I P T s0 env (I.wrReg s (r.eval I env s0) (v.eval I env s0))
  | _, env, .setpc v k, s => P (v.eval I env s0) ∧ k.SetpcOK I P T s0 env (I.setPc s (v.eval I env s0))
  | _, env, .wcsr c v k, s => k.SetpcOK I P T s0 env (I.wrCsr s c (v.eval I env s0))
  | _, env, .ite c a b, s =>
    if (c.eval I env s0 : Bool) then a.SetpcOK I P T s0 env s else b.SetpcOK I P T s0 env s
  | _, env, .load n a k, s => ∀ v, I.rdMem s n (a.eval I env s0) = .ok v → k.SetpcOK I P T s0 (.cons v env) s
  | _, env, .store n a v k, s =>
    ∀ s', I.wrMem s n (a.eval I env s0) (v.eval I env s0) = (none, s') → k.SetpcOK I P T s0 env s'
  | _, env, .rdcsr c k, s => k.SetpcOK I P T s0 (.cons (I.rdCsr s (c.eval I env s0)) env) s
  | _, env, .wrcsr c v k, s => k.SetpcOK I P T s0 env (I.wrCsr s (c.eval I env s0) (v.eval I env s0))
  | _, env, .xret k, s => k.SetpcOK I P T s0 (.cons (I.xret s).1 env) (I.xret s).2
  | _, _, .trapAt c _, s => T c s
  | _, _, .ret, _ | _, _, .trap _ _, _ | _, _, .illegal, _ | _, _, .wait, _ => True

end LIFT.ISem

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (archIface archRdCsr archWrCsr archWrMem resValidCsr resAddrCsr isemSig64 archRun toResult semOf
  semOfC semOf0 semOf1 semOf2 semOf3 semOf4 semOf5 semOf6 semOf7 semOf8 semOf9 semOf10 semOf11 trapPriv)

/-- The condition on a `trapAt`: it traps from the privilege of the state it is reached in. -/
def TrapP (c : Arch_Model.ExceptionType) (m : Arch_Model.Machine) : Prop := trapPriv c = m.priv

/-- `SetpcOK` with an even pc and `TrapP`. -/
abbrev PcOK {Γ : List Ty} (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (a0 : Arch_Model.Machine) (env : Env Γ)
    (m : Arch_Model.Machine) : Prop :=
  t.SetpcOK archIface (fun v => v.getLsbD 0 = false) TrapP a0 env m

variable {a : Arch_Model.Machine} {s : St}

/-! ## `Arch_Model`'s interface leaves `nextPC` alone, but for `setPc` -/

theorem wX_npc (m : Arch_Model.Machine) (r : BitVec 5) (v : BitVec 64) : (Arch_Model.wX_bits m r v).nextPC = m.nextPC := by
  unfold Arch_Model.wX_bits; split <;> rfl

theorem write_CSR_npc (m : Arch_Model.Machine) (c : BitVec 12) (v : BitVec 64) :
    (Arch_Model.write_CSR m c v).2.nextPC = m.nextPC := by
  unfold Arch_Model.write_CSR Arch_Model.set_mtvec Arch_Model.set_xepc Arch_Model.set_stvec
  split <;> (try dsimp only) <;> (try split) <;> rfl

/-- The TLB lookup or walk changes only the TLB. -/
theorem translate_frame (m : Arch_Model.Machine) (asid : BitVec 16) (base : BitVec 44) (vpn : BitVec 27)
    (ac : Arch_Model.AccessType) (p : LIFTRV.Priv) (mxr sum : Bool) (r : Arch_Model.Result (BitVec 44) Arch_Model.PTW_Error)
    (m' : Arch_Model.Machine) (h : Arch_Model.translate m asid base vpn ac p mxr sum = (r, m')) :
    ∃ t, m' = { m with tlb := t } := by
  unfold Arch_Model.translate Arch_Model.translate_TLB_miss Arch_Model.add_to_TLB at h
  repeat' split at h
  all_goals (simp only [Prod.mk.injEq] at h; obtain ⟨-, rfl⟩ := h; first | exact ⟨m.tlb, rfl⟩ | exact ⟨_, rfl⟩)

/-- A translation changes only the TLB. -/
theorem translateAddr_frame (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    ∃ t, (Arch_Model.translateAddr m v ac).2 = { m with tlb := t } := by
  unfold Arch_Model.translateAddr
  dsimp only
  split
  · exact ⟨m.tlb, rfl⟩
  · split
    · exact ⟨m.tlb, rfl⟩
    · split <;> (rename_i heq; obtain ⟨t, rfl⟩ := translate_frame _ _ _ _ _ _ _ _ _ _ heq; exact ⟨t, rfl⟩)

theorem xlatFill_npc (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    (Arch_Model.xlatFill m v ac).nextPC = m.nextPC := by
  obtain ⟨t, ht⟩ := translateAddr_frame m v ac
  simp only [Arch_Model.xlatFill, ht]

theorem wrCsr_npc (m : Arch_Model.Machine) (c : BitVec 12) (v : BitVec 64) : (archIface.wrCsr m c v).nextPC = m.nextPC := by
  show (archWrCsr m c v).nextPC = _
  unfold archWrCsr
  repeat' (split; first | rfl | exact xlatFill_npc _ _ _ | skip)
  all_goals first | rfl | exact xlatFill_npc _ _ _ | exact write_CSR_npc m c v

theorem xret_npc (m : Arch_Model.Machine) : (archIface.xret m).2.nextPC = m.nextPC := by
  simp only [archIface, Arch_Model.exception_handler]

theorem align_pc_even (m : Arch_Model.Machine) (t : BitVec 64) : (Arch_Model.align_pc m t).getLsbD 0 = false := by
  unfold Arch_Model.align_pc
  split <;> simp [Arch_Model.updateSubrange]

/-- MRET's return address is even (`align_pc mepc`). -/
theorem xret_even (m : Arch_Model.Machine) : (archIface.xret m).1.getLsbD 0 = false := by
  simp only [archIface, Arch_Model.exception_handler, Arch_Model.get_xepc]
  exact align_pc_even _ _

/-- MRET's return address, as `Arch_Model`'s handler gives it. -/
theorem mret_even (m : Arch_Model.Machine) (p : LIFTRV.Priv) (pc : BitVec 64) :
    (Arch_Model.exception_handler m p .CTL_MRET pc).1.getLsbD 0 = false := by
  simp only [Arch_Model.exception_handler, Arch_Model.get_xepc]
  exact align_pc_even _ _

/-- SRET's return address: `sepc` read through `align_pc` (`get_xepc`), so even. -/
theorem sepc_even (m : Arch_Model.Machine) : (archRdCsr m 0x141#12).getLsbD 0 = false := by
  have e : archRdCsr m 0x141#12 = Arch_Model.get_xepc m .supervisor := rfl
  rw [e]
  exact align_pc_even _ _

theorem sepc_even' (m : Arch_Model.Machine) : (archRdCsr m 0x141#12)[0] = false := by
  simpa using sepc_even m

theorem htif_store_npc (m : Arch_Model.Machine) (p : BitVec 64) (w : Nat) (d : BitVec (8 * w)) :
    (Arch_Model.htif_store m p w d).2.nextPC = m.nextPC := by
  unfold Arch_Model.htif_store
  dsimp only
  repeat' split
  all_goals rfl

/-- A write `memOKW64` accepts leaves `nextPC` alone. -/
theorem wrMem_npc {m : Arch_Model.Machine} {n : Nat} {x : BitVec 64} (hm : memOKW64 m n x) (v : BitVec (8 * n)) :
    (archIface.wrMem m n x v).2.nextPC = m.nextPC := by
  rcases hm with ⟨hb, rfl | hm | hm⟩
  · show (archWrMem m 0 x v).2.nextPC = _
    simp only [archWrMem, arch_xlat_bare hb x .Write (by decide), beq_self_eq_true, ite_true]
  · rw [arch_wrMem hb hm]
  · obtain rfl := hm.w4
    have e : (Arch_Model.mem_write_value m x 4 v).2.nextPC = m.nextPC := by
      rw [arch_mem_write_htif hm]
      unfold Arch_Model.mmio_write
      simp only [hm.clint, hm.htif, Bool.false_eq_true, ite_false, ite_true]
      exact htif_store_npc _ _ _ _
    show (archWrMem m 4 x v).2.nextPC = _
    have h40 : ((4 : Nat) == 0) = false := rfl
    simp only [archWrMem, arch_xlat_bare hb x .Write (by decide), h40, Bool.false_eq_true, ite_false]
    split <;> simp_all

/-- **`nextPC` through a run**: if every access of the run is covered and every `setpc` sets an even pc, an even
`nextPC` stays even. -/
theorem exec_npc {a0 : Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine),
    t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a0 env m →
    PcOK t a0 env m → m.nextPC.getLsbD 0 = false →
    (t.exec archIface a0 env m).2.nextPC.getLsbD 0 = false
  | _, _, .ret, _, _, _, hn => hn
  | _, _, .trap c x, _, _, _, hn => hn
  | _, env, .wreg r x k, m, hok, hp, hn => exec_npc env k _ hok hp (by
      show (Arch_Model.wX_bits m _ _).nextPC.getLsbD 0 = false
      rw [wX_npc]; exact hn)
  | _, env, .setpc x k, m, hok, hp, hn => exec_npc env k _ hok hp.2 hp.1
  | _, env, .wcsr c x k, m, hok, hp, hn => exec_npc env k _ hok.2 hp (by rw [wrCsr_npc]; exact hn)
  | _, env, .ite c x y, m, hok, hp, hn => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [PcOK, LIFT.ISem.Stmt.SetpcOK] at hp
    simp only [Stmt.exec]
    split
    · next hc =>
      simp only [hc, ↓reduceIte] at hok hp
      exact exec_npc env x m hok hp hn
    · next hc =>
      simp only [hc, Bool.false_eq_true, ↓reduceIte] at hok hp
      exact exec_npc env y m hok hp hn
  | _, env, .load n x k, m, hok, hp, hn => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [PcOK, LIFT.ISem.Stmt.SetpcOK] at hp
    simp only [Stmt.exec]
    cases hr : archIface.rdMem m n (x.eval archIface env a0) with
    | ok v => exact exec_npc _ k m (hok.2 v hr) (hp v hr) hn
    | error e => exact hn
  | _, env, .store n x y k, m, hok, hp, hn => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [PcOK, LIFT.ISem.Stmt.SetpcOK] at hp
    have hw := wrMem_npc hok.1 (y.eval archIface env a0)
    simp only [Stmt.exec]
    rcases he : archIface.wrMem m n (x.eval archIface env a0) (y.eval archIface env a0) with ⟨o, m'⟩
    rw [he] at hw
    cases o with
    | none => exact exec_npc _ k m' (hok.2 m' he) (hp m' he) (by simp only at hw; rw [hw]; exact hn)
    | some e => simp only at hw ⊢; rw [hw]; exact hn
  | _, env, .rdcsr c k, m, hok, hp, hn => exec_npc _ k _ hok.2 hp hn
  | _, env, .wrcsr c x k, m, hok, hp, hn => exec_npc _ k _ hok.2 hp (by rw [wrCsr_npc]; exact hn)
  | _, env, .xret k, m, hok, hp, hn => exec_npc _ k _ hok hp (by rw [xret_npc]; exact hn)
  | _, _, .illegal, _, _, _, hn => hn
  | _, _, .wait, _, _, _, hn => hn
  | _, _, .trapAt c x, _, _, _, hn => hn

/-- ECALL's `trapAt`: the cause it names follows the privilege it tests. -/
macro "trap_priv_tac" : tactic => `(tactic| (
  rcases hq : (_ : Arch_Model.Machine).priv with _ | _ | _ <;>
    simp_all [Arch_Model.privLevel_to_bits, LIFTRV64Sail.ISem.trapPriv]))

/-- **A `trapAt` outcome traps from the privilege of the state it ends in** (`TrapP`), through a run whose accesses
are covered and whose `trapAt`s satisfy `TrapP` where they are reached. -/
theorem exec_trapP {a0 : Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine),
    t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a0 env m → PcOK t a0 env m →
    ∀ e pc, (t.exec archIface a0 env m).1 = .trapAt e pc → TrapP e (t.exec archIface a0 env m).2
  | _, _, .ret, _, _, _, e, pc, h => by simp [Stmt.exec] at h
  | _, _, .trap c x, _, _, _, e, pc, h => by simp [Stmt.exec] at h
  | _, env, .wreg r x k, m, hok, hp, e, pc, h => exec_trapP env k _ hok hp e pc h
  | _, env, .setpc x k, m, hok, hp, e, pc, h => exec_trapP env k _ hok hp.2 e pc h
  | _, env, .wcsr c x k, m, hok, hp, e, pc, h => exec_trapP env k _ hok.2 hp e pc h
  | _, env, .ite c x y, m, hok, hp, e, pc, h => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [PcOK, LIFT.ISem.Stmt.SetpcOK] at hp
    simp only [Stmt.exec] at h ⊢
    split
    · next hc =>
      simp only [hc, ↓reduceIte] at hok hp h
      exact exec_trapP env x m hok hp e pc h
    · next hc =>
      simp only [hc, Bool.false_eq_true, ↓reduceIte] at hok hp h
      exact exec_trapP env y m hok hp e pc h
  | _, env, .load n x k, m, hok, hp, e, pc, h => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [PcOK, LIFT.ISem.Stmt.SetpcOK] at hp
    simp only [Stmt.exec] at h ⊢
    cases hr : archIface.rdMem m n (x.eval archIface env a0) with
    | ok v => rw [hr] at h; exact exec_trapP _ k m (hok.2 v hr) (hp v hr) e pc h
    | error e' => rw [hr] at h; simp at h
  | _, env, .store n x y k, m, hok, hp, e, pc, h => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [PcOK, LIFT.ISem.Stmt.SetpcOK] at hp
    simp only [Stmt.exec] at h ⊢
    rcases he : archIface.wrMem m n (x.eval archIface env a0) (y.eval archIface env a0) with ⟨o, m'⟩
    rw [he] at h
    cases o with
    | none => exact exec_trapP _ k m' (hok.2 m' he) (hp m' he) e pc h
    | some e' => simp at h
  | _, env, .rdcsr c k, m, hok, hp, e, pc, h => exec_trapP _ k _ hok.2 hp e pc h
  | _, env, .wrcsr c x k, m, hok, hp, e, pc, h => exec_trapP _ k _ hok.2 hp e pc h
  | _, env, .xret k, m, hok, hp, e, pc, h => exec_trapP _ k _ hok hp e pc h
  | _, _, .illegal, _, _, _, e, pc, h => by simp [Stmt.exec] at h
  | _, _, .wait, _, _, _, e, pc, h => by simp [Stmt.exec] at h
  | _, env, .trapAt c x, m, _, hp, e, pc, h => by
    simp only [Stmt.exec, Outcome.trapAt.injEq] at h
    obtain ⟨rfl, -⟩ := h
    exact hp

set_option hygiene false in
/-- `SetpcOK` of a row's term from the side condition `hs`: unfold the term and evaluate; a jump's target is even
by `hs` or by JALR's `&&& ~1`, MRET's by `xret_even`. -/
macro "pc_tac" : tactic => `(tactic| (
  try simp only [ExecSide, BitVec.zeroExtend] at hs
  isem_unfold
  simp [PcOK, LIFT.ISem.Stmt.SetpcOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, xret_even,
    mret_even, sepc_even, sepc_even', TrapP, trapPriv]
  try (intros; first | exact hs | simpa using mret_even _ _ _ | trap_priv_tac)))

theorem semOf0_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf0 i = some x) : PcOK x.t a x.env a := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf1_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf1 i = some x) : PcOK x.t a x.env a := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf2_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf2 i = some x) : PcOK x.t a x.env a := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf3_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf3 i = some x) : PcOK x.t a x.env a := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf4_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf4 i = some x) : PcOK x.t a x.env a := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf5_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf5 i = some x) : PcOK x.t a x.env a := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf6_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf6 i = some x) : PcOK x.t a x.env a := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf7_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf7 i = some x) : PcOK x.t a x.env a := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf8_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf8 i = some x) : PcOK x.t a x.env a := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf9_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf9 i = some x) : PcOK x.t a x.env a := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf10_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf10 i = some x) : PcOK x.t a x.env a := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf11_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf11 i = some x) : PcOK x.t a x.env a := by
  unfold semOf11 at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOfC_pc {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOfC i = some x) : PcOK x.t a x.env a := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; pc_tac)

theorem semOf_pc (hs : ExecSide a i) {x : Inst isemSig64 Arch_Model.ExceptionType} (hx : semOf i = some x) :
    PcOK x.t a x.env a := by
  unfold semOf at hx
  rcases orElse_some hx with hx | hx; · exact semOf0_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf1_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf2_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf3_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf4_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf5_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf6_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf7_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf8_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf9_pc hs hx
  rcases orElse_some hx with hx | hx; · exact semOf10_pc hs hx
  exact semOf11_pc hs hx

/-- The three facts of a row of `semOf` on `Arch_Model`'s side (`csrsIn`, `AccessOKG`, an AMO's in RAM with no literal
load fault). -/
theorem semOf_arch (hs : ExecSide a i) {x : Inst isemSig64 Arch_Model.ExceptionType} (hx : semOf i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf at hx
  rcases orElse_some hx with hx | hx; · exact semOf0_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf1_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf2_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf3_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf4_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf5_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf6_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf7_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf8_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf9_row hs hx
  rcases orElse_some hx with hx | hx; · exact semOf10_row hs hx
  exact semOf11_row hs hx

/-- `Arch_Model.execute` on a kind is its term run on the machine (the AMO fix-up idle). -/
theorem arch_execute_covered {i : Arch_Model.Instr} (hi : covered i) (hs : ExecSide a i) :
    ∃ (x : Inst isemSig64 Arch_Model.ExceptionType), Arch_Model.execute a i = archRun x.t x.env a ∧
      x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧ PcOK x.t a x.env a := by
  rcases hi with hi | hi
  · obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
    obtain ⟨-, ac, n⟩ := semOf_arch hs hx
    exact ⟨x, arch_execute_semOf hx (amoPre_of_side hs) n, ac, semOf_pc hs hx⟩
  · obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
    obtain ⟨-, ac, h0⟩ := semOfC_row hs hx
    exact ⟨x, by simp only [Arch_Model.execute, h0, hx] <;> rfl, ac, semOfC_pc hs hx⟩

/-- **`nextPC` stays even** through every kind under its side condition. -/
theorem execute_nextPC_even {i : Arch_Model.Instr} (hi : covered i) (hs : ExecSide a i)
    (hn : a.nextPC.getLsbD 0 = false) : (Arch_Model.execute a i).2.nextPC.getLsbD 0 = false := by
  obtain ⟨x, he, ac, pc⟩ := arch_execute_covered hi hs
  rw [he]
  exact exec_npc x.env x.t a ac pc hn

/-! ## A trap result is a trap -/

theorem toResult_trap {o : Outcome Arch_Model.ExceptionType 64} {p : LIFTRV.Priv} {ctl : Arch_Model.ctl_result}
    {pc : BitVec 64} (h : toResult o = .Trap p ctl pc) :
    ∃ e, o = .trapAt e pc ∧ p = trapPriv e ∧ ctl = .CTL_TRAP { trap := e, excinfo := none } := by
  cases o <;> simp [toResult] at h
  obtain ⟨h1, h2, h3⟩ := h
  exact ⟨_, by rw [h3], h1.symm, h2.symm⟩

/-- **A trap result is a trap from the current privilege**: on a kind under its side condition,
`execute` returns `Trap` only with `CTL_TRAP` (ECALL), from the privilege of the machine after it. -/
theorem execute_trap {i : Arch_Model.Instr} (hi : covered i) (hs : ExecSide a i) {p : LIFTRV.Priv}
    {ctl : Arch_Model.ctl_result} {pc : BitVec 64} (h : (Arch_Model.execute a i).1 = .Trap p ctl pc) :
    p = (Arch_Model.execute a i).2.priv ∧ ∃ ex, ctl = .CTL_TRAP ex := by
  obtain ⟨x, he, ac, pcok⟩ := arch_execute_covered hi hs
  rw [he] at h ⊢
  simp only [archRun] at h ⊢
  obtain ⟨e, ho, rfl, rfl⟩ := toResult_trap h
  exact ⟨exec_trapP x.env x.t a ac pcok e pc ho, _, rfl⟩

end LIFTRV64Sail.Sail_Bridge
