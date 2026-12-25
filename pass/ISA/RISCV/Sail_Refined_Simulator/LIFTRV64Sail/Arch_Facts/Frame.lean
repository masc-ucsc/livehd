/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, facts of `RV64_Arch_Model` alone: the frame of an instruction

**An instruction changes memory only at the bytes the runner's page-table fold writes for it**, for every machine and
every instruction (`execute_frame_all`), and never at or above 2^32 (`execute_high`). On `RV64_Arch_Model`'s side alone:
- the handlers, the fetch, the clock and the CSR file write no memory (`*_mem`); the fetch changes only the TLB
  (`fetch_frame`); a 32-bit word's low bits are 0b11 and a parcel's are not (`fetch_base_low`, `fetch_rvc`); the fetch
  does not read `minstret_increment` (`fetch_inc`);
- a write writes only its bytes at its physical address (`archWrMem_frame`), only in RAM or ROM, so below 2^32
  (`archWrMem_high`: `within_phys_mem`; an MMIO write changes no memory), and nothing when it faults
  (`archWrMem_fault`);
- a term writes only where its stores do (`exec_mem_frame`, with the access predicate `Stmt.AccessOKG` and the store
  predicate `okWF`), and never at or above 2^32 (`exec_mem_high`);
- each row's stores are at the bytes `Run.fold` computes for the instruction (`footOf`, the tables' `semOf*_frame`): a
  store's and SC's at the translation for a write (SC's probe fills the TLB first, `wr0_fill`, and a second translation
  gives the same address, `xlatPA_fill_eq`), an AMO's at its `ReadWrite` translation. **An AMO needs no side
  condition**: its fix-up before the term (`amoPre`) traps when the aligned AMO's `ReadWrite` translation fails;
  otherwise that translation gives a physical address, and the term's write after the fill lands there
  (`amoPre_pa`, `translateAddr_rw_fill`); a misaligned AMO's term traps before it writes;
- an instruction that does not retire writes no memory (every store comes last in its term, `storeLast`, and a store
  that faults writes nothing: `execute_nonret`).

Sail-free: `.build-proj.sh` builds it (through `LIFTRV64Sail.Audit`); the bridge (`Sail_Bridge/Fold.lean`) and the fast
engines' slow path use it. The names keep the bridge's namespace, where they were first proved.
-/
import LIFTRV64Sail.Arch_Facts.Xlat
import LIFTRV64Sail.Arch_Facts.Access
import LIFTRV64Sail.Run

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open LIFT.ISem
open LIFTRV64Sail.ISem (archIface archRdCsr archWrCsr archRdMem archWrMem isemSig64 archRun toResult semOf semOfC
  semOf0 semOf1 semOf2 semOf3 semOf4 semOf5 semOf6 semOf7 semOf8 semOf9 semOf10 semOf11)

theorem trap_handler_mem (m : RV64_Arch_Model.Machine) (d : LIFTRV.Priv) (i : Bool) (c : BitVec 6) (pc : BitVec 64)
    (info : Option (BitVec 64)) : (RV64_Arch_Model.trap_handler m d i c pc info).2.mem = m.mem := by
  unfold RV64_Arch_Model.trap_handler; split <;> rfl

theorem exception_handler_mem (m : RV64_Arch_Model.Machine) (p : LIFTRV.Priv) (ctl : RV64_Arch_Model.ctl_result) (pc : BitVec 64) :
    (RV64_Arch_Model.exception_handler m p ctl pc).2.mem = m.mem := by
  unfold RV64_Arch_Model.exception_handler; split
  · exact trap_handler_mem _ _ _ _ _ _
  · rfl
  · rfl

theorem handle_exception_mem (m : RV64_Arch_Model.Machine) (v : BitVec 64) (e : RV64_Arch_Model.ExceptionType) :
    (RV64_Arch_Model.handle_exception m v e).mem = m.mem := by
  unfold RV64_Arch_Model.handle_exception
  dsimp only
  exact exception_handler_mem _ _ _ _

theorem handle_interrupt_mem (m : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.InterruptType) (p : LIFTRV.Priv) :
    (RV64_Arch_Model.handle_interrupt m i p).mem = m.mem := by
  unfold RV64_Arch_Model.handle_interrupt
  dsimp only
  exact trap_handler_mem _ _ _ _ _ _

theorem tick_clock_mem (m : RV64_Arch_Model.Machine) : (RV64_Arch_Model.tick_clock m).mem = m.mem := by
  unfold RV64_Arch_Model.tick_clock RV64_Arch_Model.clint_dispatch; split <;> rfl

theorem write_CSR_mem (m : RV64_Arch_Model.Machine) (c : BitVec 12) (v : BitVec 64) :
    (RV64_Arch_Model.write_CSR m c v).2.mem = m.mem := by
  unfold RV64_Arch_Model.write_CSR
  split <;> first | rfl | (simp only [RV64_Arch_Model.set_mtvec, RV64_Arch_Model.set_stvec, RV64_Arch_Model.set_xepc]; (try split) <;> rfl)

theorem flush_TLB_mem (m : RV64_Arch_Model.Machine) (a : Option (BitVec 16)) (v : Option (BitVec 64)) :
    (RV64_Arch_Model.flush_TLB m a v).mem = m.mem := rfl

theorem xlatFill_mem (m : RV64_Arch_Model.Machine) (v : BitVec 64) (ac : RV64_Arch_Model.AccessType) :
    (RV64_Arch_Model.xlatFill m v ac).mem = m.mem := (fill_same m v ac).1

theorem archWrCsr_mem (m : RV64_Arch_Model.Machine) (c : BitVec 12) (v : BitVec 64) :
    (archWrCsr m c v).mem = m.mem := by
  unfold archWrCsr
  repeat' split
  all_goals first | rfl | exact xlatFill_mem _ _ _ | exact exception_handler_mem _ _ _ _ | exact write_CSR_mem _ _ _

theorem wX_bits_mem (m : RV64_Arch_Model.Machine) (r : BitVec 5) (v : BitVec 64) : (RV64_Arch_Model.wX_bits m r v).mem = m.mem := by
  unfold RV64_Arch_Model.wX_bits; split <;> rfl

/-- The fetch changes only the TLB. -/
theorem fetch_frame (m : RV64_Arch_Model.Machine) : ∃ t, (RV64_Arch_Model.fetch m).2 = { m with tlb := t } := by
  unfold RV64_Arch_Model.fetch
  split
  · exact ⟨m.tlb, rfl⟩
  · split
    next e m1 heq =>
      obtain ⟨t1, rfl⟩ := xlat_frame_of heq
      exact ⟨t1, rfl⟩
    next p m1 heq =>
      obtain ⟨t1, rfl⟩ := xlat_frame_of heq
      dsimp only
      split
      · exact ⟨t1, rfl⟩
      · split
        · exact ⟨t1, rfl⟩
        · split
          next e2 m2 heq2 =>
            obtain ⟨t2, rfl⟩ := xlat_frame_of heq2
            exact ⟨t2, rfl⟩
          next p2 m2 heq2 =>
            obtain ⟨t2, rfl⟩ := xlat_frame_of heq2
            dsimp only
            split <;> exact ⟨t2, rfl⟩

theorem fetch_mem (m : RV64_Arch_Model.Machine) : (RV64_Arch_Model.fetch m).2.mem = m.mem := by
  obtain ⟨t, ht⟩ := fetch_frame m
  rw [ht]


/-! ## A write changes memory only at its bytes -/

theorem writeBytes_frame : ∀ (n : Nat) (mem : LIFT.Mem) (a : Nat) (v : BitVec (8 * n)) (k : Nat), (k < a ∨ a + n ≤ k) →
    RV64_Arch_Model.writeBytes mem a n v k = mem k
  | 0, mem, a, v, k, _ => rfl
  | n + 1, mem, a, v, k, hk => by
    rw [RV64_Arch_Model.writeBytes, writeBytes_frame n _ (a + 1) _ k (by omega)]
    simp only [LIFT.Mem.write]
    rw [ite_eq_right (by omega)]

theorem clint_store_mem (m : RV64_Arch_Model.Machine) (pa : BitVec 64) (w : Nat) (d : BitVec (8 * w)) :
    (RV64_Arch_Model.clint_store m pa w d).2.mem = m.mem := by
  unfold RV64_Arch_Model.clint_store RV64_Arch_Model.clint_dispatch
  dsimp only
  repeat' split
  all_goals rfl

theorem htif_store_mem (m : RV64_Arch_Model.Machine) (pa : BitVec 64) (w : Nat) (d : BitVec (8 * w)) :
    (RV64_Arch_Model.htif_store m pa w d).2.mem = m.mem := by
  unfold RV64_Arch_Model.htif_store
  dsimp only
  split <;> rfl

theorem mmio_write_mem (m : RV64_Arch_Model.Machine) (pa : BitVec 64) (w : Nat) (d : BitVec (8 * w)) :
    (RV64_Arch_Model.mmio_write m pa w d).2.mem = m.mem := by
  unfold RV64_Arch_Model.mmio_write
  split
  · exact clint_store_mem _ _ _ _
  · split
    · exact htif_store_mem _ _ _ _
    · rfl

theorem mem_write_value_frame (m : RV64_Arch_Model.Machine) (pa : BitVec 64) (n : Nat) (v : BitVec (8 * n)) (k : Nat)
    (hk : k < pa.toNat ∨ pa.toNat + n ≤ k) : (RV64_Arch_Model.mem_write_value m pa n v).2.mem k = m.mem k := by
  unfold RV64_Arch_Model.mem_write_value RV64_Arch_Model.checked_mem_write
  split
  · rw [mmio_write_mem]
  · split
    · exact writeBytes_frame n m.mem pa.toNat v k hk
    · rfl

theorem mem_write_value_err (m : RV64_Arch_Model.Machine) (pa : BitVec 64) (n : Nat) (v : BitVec (8 * n))
    {e : RV64_Arch_Model.ExceptionType} (he : (RV64_Arch_Model.mem_write_value m pa n v).1 = .Err e) :
    (RV64_Arch_Model.mem_write_value m pa n v).2.mem = m.mem := by
  revert he
  unfold RV64_Arch_Model.mem_write_value RV64_Arch_Model.checked_mem_write
  split
  · intro _; rw [mmio_write_mem]
  · split
    · intro he; cases he
    · intro _; rfl

theorem archWrMem_snd (m : RV64_Arch_Model.Machine) (n : Nat) (x : BitVec 64) (v : BitVec (8 * n)) :
    (archWrMem m n x v).2 = match RV64_Arch_Model.translateAddr m x .Write with
      | (.Err _, m') => m'
      | (.Ok pa, m') => if n == 0 then m' else (RV64_Arch_Model.mem_write_value m' pa n v).2 := by
  unfold archWrMem
  rcases RV64_Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  cases r with
  | Err e => rfl
  | Ok pa =>
    dsimp only
    split
    · rfl
    · rcases RV64_Arch_Model.mem_write_value m' pa n v with ⟨r2, m2⟩
      cases r2 <;> rfl

/-- **A write changes memory only at its bytes**: those at the physical address its translation gives (none when the
translation fails, when it writes no byte, or when it writes an MMIO device). -/
theorem archWrMem_frame (m : RV64_Arch_Model.Machine) (n : Nat) (x : BitVec 64) (v : BitVec (8 * n)) (k : Nat)
    (hk : ∀ pa, RV64_Arch_Model.xlatPA m x .Write = .Ok pa → n = 0 ∨ k < pa.toNat ∨ pa.toNat + n ≤ k) :
    (archWrMem m n x v).2.mem k = m.mem k := by
  rw [archWrMem_snd]
  rcases hT : RV64_Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  obtain ⟨t, rfl⟩ := xlat_frame_of hT
  cases r with
  | Err e => rfl
  | Ok pa =>
    have hp : RV64_Arch_Model.xlatPA m x .Write = .Ok pa := by simp [RV64_Arch_Model.xlatPA, hT]
    dsimp only
    split
    · rfl
    · next hn =>
      rcases hk pa hp with h0 | hk'
      · subst h0; simp at hn
      · exact mem_write_value_frame _ pa n v k hk'

/-- A write that faults changes no memory. -/
theorem archWrMem_fault (m : RV64_Arch_Model.Machine) (n : Nat) (x : BitVec 64) (v : BitVec (8 * n))
    {e : RV64_Arch_Model.ExceptionType} (he : (archWrMem m n x v).1 = some e) : (archWrMem m n x v).2.mem = m.mem := by
  revert he
  unfold archWrMem
  rcases hT : RV64_Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  obtain ⟨t, rfl⟩ := xlat_frame_of hT
  cases r with
  | Err e => intro _; rfl
  | Ok pa =>
    dsimp only
    split
    · intro he; cases he
    · rcases hw : RV64_Arch_Model.mem_write_value { m with tlb := t } pa n v with ⟨r2, m2⟩
      cases r2 with
      | Ok b => intro he; cases he
      | Err e2 =>
        intro _
        have := mem_write_value_err { m with tlb := t } pa n v (e := e2) (by rw [hw])
        rw [hw] at this
        exact this

/-- A write of no byte changes no memory (only its translation's TLB fill). -/
theorem archWrMem_zero_mem (m : RV64_Arch_Model.Machine) (x : BitVec 64) (v : BitVec (8 * 0)) :
    (archWrMem m 0 x v).2.mem = m.mem := by
  rw [archWrMem_snd]
  rcases hT : RV64_Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  obtain ⟨t, rfl⟩ := xlat_frame_of hT
  cases r <;> rfl

/-! ## A term's memory -/

/-- The term has no store. -/
def noStore : {Γ : List Ty} → Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ → Bool
  | _, .store _ _ _ _ => false
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .load _ _ k | _, .rdcsr _ k | _, .wrcsr _ _ k
  | _, .xret k => noStore k
  | _, .ite _ x y => noStore x && noStore y
  | _, .ret | _, .trap _ _ | _, .illegal | _, .wait | _, .trapAt _ _ => true

/-- A term with no store changes no memory. -/
theorem exec_mem_noStore {a0 : RV64_Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ) (m : RV64_Arch_Model.Machine), noStore t = true →
    (t.exec archIface a0 env m).2.mem = m.mem
  | _, _, .ret, _, _ => rfl
  | _, _, .trap _ _, _, _ => rfl
  | _, env, .wreg r x k, m, hn => (exec_mem_noStore env k _ hn).trans (wX_bits_mem _ _ _)
  | _, env, .setpc x k, m, hn => exec_mem_noStore env k _ hn
  | _, env, .wcsr c x k, m, hn => (exec_mem_noStore env k _ hn).trans (archWrCsr_mem _ _ _)
  | _, env, .ite c x y, m, hn => by
    simp only [noStore, Bool.and_eq_true] at hn
    simp only [Stmt.exec]
    split
    · exact exec_mem_noStore env x m hn.1
    · exact exec_mem_noStore env y m hn.2
  | _, env, .load n x k, m, hn => by
    simp only [Stmt.exec]
    split
    · exact exec_mem_noStore _ k m hn
    · rfl
  | _, _, .store _ _ _ _, _, hn => by simp [noStore] at hn
  | _, env, .rdcsr c k, m, hn => exec_mem_noStore _ k m hn
  | _, env, .wrcsr c x k, m, hn => (exec_mem_noStore env k _ hn).trans (archWrCsr_mem _ _ _)
  | _, env, .xret k, m, hn => (exec_mem_noStore _ k _ hn).trans (exception_handler_mem _ _ _ _)
  | _, _, .illegal, _, _ => rfl
  | _, _, .wait, _, _ => rfl
  | _, _, .trapAt _ _, _, _ => rfl

/-- Statements that always retire and write no memory. -/
def pureRet : {Γ : List Ty} → Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ → Bool
  | _, .ret => true
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .rdcsr _ k | _, .wrcsr _ _ k => pureRet k
  | _, .ite _ x y => pureRet x && pureRet y
  | _, .trap _ _ | _, .load _ _ _ | _, .store _ _ _ _ | _, .xret _ | _, .illegal | _, .wait | _, .trapAt _ _ => false

theorem exec_pureRet {a0 : RV64_Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ) (m : RV64_Arch_Model.Machine), pureRet t = true →
    (t.exec archIface a0 env m).1 = .retire ∧ (t.exec archIface a0 env m).2.mem = m.mem
  | _, _, .ret, _, _ => ⟨rfl, rfl⟩
  | _, env, .wreg r x k, m, hn => by
    obtain ⟨h1, h2⟩ := exec_pureRet env k (archIface.wrReg m (r.eval archIface env a0) (x.eval archIface env a0)) hn
    exact ⟨h1, h2.trans (wX_bits_mem _ _ _)⟩
  | _, env, .setpc x k, m, hn => exec_pureRet env k _ hn
  | _, env, .wcsr c x k, m, hn => by
    obtain ⟨h1, h2⟩ := exec_pureRet env k (archIface.wrCsr m c (x.eval archIface env a0)) hn
    exact ⟨h1, h2.trans (archWrCsr_mem _ _ _)⟩
  | _, env, .ite c x y, m, hn => by
    simp only [pureRet, Bool.and_eq_true] at hn
    simp only [Stmt.exec]
    split
    · exact exec_pureRet env x m hn.1
    · exact exec_pureRet env y m hn.2
  | _, env, .rdcsr c k, m, hn => exec_pureRet _ k m hn
  | _, env, .wrcsr c x k, m, hn => by
    obtain ⟨h1, h2⟩ := exec_pureRet env k
      (archIface.wrCsr m (c.eval archIface env a0) (x.eval archIface env a0)) hn
    exact ⟨h1, h2.trans (archWrCsr_mem _ _ _)⟩
  | _, _, .trap _ _, _, hn | _, _, .load _ _ _, _, hn | _, _, .store _ _ _ _, _, hn | _, _, .xret _, _, hn
  | _, _, .illegal, _, hn | _, _, .wait, _, hn | _, _, .trapAt _ _, _, hn => by simp [pureRet] at hn

/-- Every store of the term that writes bytes is followed by statements that retire and write no memory. -/
def storeLast : {Γ : List Ty} → Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ → Bool
  | _, .store n _ _ k => if n == 0 then storeLast k else pureRet k
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .load _ _ k | _, .rdcsr _ k | _, .wrcsr _ _ k
  | _, .xret k => storeLast k
  | _, .ite _ x y => storeLast x && storeLast y
  | _, .ret | _, .trap _ _ | _, .illegal | _, .wait | _, .trapAt _ _ => true

/-- **A term whose stores come last changes no memory unless it retires**: a store that faults writes nothing, and one
that succeeds is followed by statements that retire. -/
theorem exec_nonret_mem {a0 : RV64_Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ) (m : RV64_Arch_Model.Machine), storeLast t = true →
    (t.exec archIface a0 env m).1 ≠ .retire → (t.exec archIface a0 env m).2.mem = m.mem
  | _, _, .ret, _, _, hr => absurd rfl hr
  | _, _, .trap _ _, _, _, _ => rfl
  | _, env, .wreg r x k, m, hn, hr => (exec_nonret_mem env k _ hn hr).trans (wX_bits_mem _ _ _)
  | _, env, .setpc x k, m, hn, hr => exec_nonret_mem env k _ hn hr
  | _, env, .wcsr c x k, m, hn, hr => (exec_nonret_mem env k _ hn hr).trans (archWrCsr_mem _ _ _)
  | _, env, .ite c x y, m, hn, hr => by
    simp only [storeLast, Bool.and_eq_true] at hn
    simp only [Stmt.exec] at hr ⊢
    split
    · next hc => simp only [hc, ite_true] at hr; exact exec_nonret_mem env x m hn.1 hr
    · next hc => simp only [hc, Bool.false_eq_true, ite_false] at hr; exact exec_nonret_mem env y m hn.2 hr
  | _, env, .load n x k, m, hn, hr => by
    simp only [Stmt.exec] at hr ⊢
    split
    · next v hv => simp only [hv] at hr; exact exec_nonret_mem _ k m hn hr
    · rfl
  | _, env, .store n x v k, m, hn, hr => by
    simp only [Stmt.exec] at hr ⊢
    rcases hw : archIface.wrMem m n (x.eval archIface env a0) (v.eval archIface env a0) with ⟨o, m'⟩
    rw [hw] at hr
    by_cases h0 : n = 0
    · subst h0
      have hm' : m'.mem = m.mem := by
        have := archWrMem_zero_mem m (x.eval archIface env a0) (v.eval archIface env a0)
        rw [show archWrMem m 0 (x.eval archIface env a0) (v.eval archIface env a0) = (o, m') from hw] at this
        exact this
      simp only [storeLast, beq_self_eq_true, ite_true] at hn
      cases o with
      | none => exact (exec_nonret_mem env k m' hn hr).trans hm'
      | some e => exact hm'
    · have hn' : pureRet k = true := by simpa [storeLast, h0] using hn
      cases o with
      | none => exact absurd (exec_pureRet env k m' hn').1 hr
      | some e =>
        have hf := archWrMem_fault m n (x.eval archIface env a0) (v.eval archIface env a0) (e := e) (by
          show (archIface.wrMem m n _ _).1 = _; rw [hw])
        have hf' : (archIface.wrMem m n (x.eval archIface env a0) (v.eval archIface env a0)).2.mem = m.mem := hf
        rw [hw] at hf'
        exact hf'
  | _, env, .rdcsr c k, m, hn, hr => exec_nonret_mem _ k m hn hr
  | _, env, .wrcsr c x k, m, hn, hr => (exec_nonret_mem env k _ hn hr).trans (archWrCsr_mem _ _ _)
  | _, env, .xret k, m, hn, hr => (exec_nonret_mem _ k _ hn hr).trans (exception_handler_mem _ _ _ _)
  | _, _, .illegal, _, _, _ => rfl
  | _, _, .wait, _, _, _ => rfl
  | _, _, .trapAt _ _, _, _, _ => rfl

/-- The writes whose bytes, at the physical address their translation gives, lie in `S` (or that write no byte). -/
def okWF (S : Nat → Prop) (m : RV64_Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop :=
  n = 0 ∨ ∀ pa, RV64_Arch_Model.xlatPA m x .Write = .Ok pa → ∀ j, j < n → S (pa.toNat + j)

/-- **A term whose writes lie in `S` changes memory only in `S`.** -/
theorem exec_mem_frame {a0 : RV64_Arch_Model.Machine} (S : Nat → Prop) : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ) (m : RV64_Arch_Model.Machine),
    t.AccessOKG archIface (fun _ _ _ => True) (okWF S) (fun _ => true) (fun _ => true) (fun _ _ _ => True) a0 env m →
    ∀ k, ¬ S k → (t.exec archIface a0 env m).2.mem k = m.mem k
  | _, _, .ret, _, _, k, _ => rfl
  | _, _, .trap _ _, _, _, k, _ => rfl
  | _, env, .wreg r x k, m, hok, j, hj => by
    have := exec_mem_frame S env k _ hok j hj
    exact this.trans (congrArg (fun f : LIFT.Mem => f j) (wX_bits_mem _ _ _))
  | _, env, .setpc x k, m, hok, j, hj => exec_mem_frame S env k _ hok j hj
  | _, env, .wcsr c x k, m, hok, j, hj => by
    have := exec_mem_frame S env k _ hok.2 j hj
    exact this.trans (congrArg (fun f : LIFT.Mem => f j) (archWrCsr_mem _ _ _))
  | _, env, .ite c x y, m, hok, j, hj => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [Stmt.exec]
    split
    · next hc => simp only [hc, ↓reduceIte] at hok; exact exec_mem_frame S env x m hok j hj
    · next hc => simp only [hc, Bool.false_eq_true, ↓reduceIte] at hok; exact exec_mem_frame S env y m hok j hj
  | _, env, .load n x k, m, hok, j, hj => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [Stmt.exec]
    split
    · next v hv => exact exec_mem_frame S _ k m (hok.2 v hv) j hj
    · rfl
  | _, env, .store n x v k, m, hok, j, hj => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    have hw : (archIface.wrMem m n (x.eval archIface env a0) (v.eval archIface env a0)).2.mem j = m.mem j := by
      apply archWrMem_frame
      intro pa hp
      rcases hok.1 with h0 | hS
      · exact Or.inl h0
      · refine Or.inr ?_
        rcases Nat.lt_or_ge j pa.toNat with h1 | h1
        · exact Or.inl h1
        · rcases Nat.lt_or_ge j (pa.toNat + n) with h2 | h2
          · exfalso
            apply hj
            have := hS pa hp (j - pa.toNat) (by omega)
            rwa [show pa.toNat + (j - pa.toNat) = j by omega] at this
          · exact Or.inr h2
    simp only [Stmt.exec]
    rcases he : archIface.wrMem m n (x.eval archIface env a0) (v.eval archIface env a0) with ⟨o, m'⟩
    rw [he] at hw
    cases o with
    | none => exact (exec_mem_frame S env k m' (hok.2 m' he) j hj).trans hw
    | some e => exact hw
  | _, env, .rdcsr c k, m, hok, j, hj => exec_mem_frame S _ k m hok.2 j hj
  | _, env, .wrcsr c x k, m, hok, j, hj => by
    have := exec_mem_frame S env k _ hok.2 j hj
    exact this.trans (congrArg (fun f : LIFT.Mem => f j) (archWrCsr_mem _ _ _))
  | _, env, .xret k, m, hok, j, hj => by
    have := exec_mem_frame S _ k _ hok j hj
    exact this.trans (congrArg (fun f : LIFT.Mem => f j) (exception_handler_mem _ _ _ _))
  | _, _, .illegal, _, _, k, _ => rfl
  | _, _, .wait, _, _, k, _ => rfl
  | _, _, .trapAt _ _, _, _, k, _ => rfl


theorem orElse_some {α : Type} {o₁ o₂ : Option α} {x : α} (h : (o₁ <|> o₂) = some x) : o₁ = some x ∨ o₂ = some x := by
  cases o₁ with
  | none => exact Or.inr h
  | some y => exact Or.inl h

/-- A write of no byte that succeeds leaves the machine of its translation's TLB fill (SC's probe). -/
theorem wr0_fill {m s' : RV64_Arch_Model.Machine} {x : BitVec 64} {v : BitVec (8 * 0)}
    (h : LIFTRV64Sail.ISem.archWrMem m 0 x v = (none, s')) : s' = RV64_Arch_Model.xlatFill m x .Write := by
  unfold RV64_Arch_Model.xlatFill
  simp only [LIFTRV64Sail.ISem.archWrMem, beq_self_eq_true, ite_true] at h
  rcases hT : RV64_Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  rw [hT] at h
  cases r <;> simp at h
  exact h.symm

/-! ## The bytes an instruction writes -/

/-- **The bytes an instruction may write**, as the runner's page-table fold (`Run.fold`) computes them on the machine
`m`: a store's or SC's `[pa, pa + w)` at its translation for a write, an AMO's at its `ReadWrite` translation. -/
def footOf (m : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.Instr) : Option (Nat × Nat) :=
  match LIFTRV64Sail.Run.memOf m i with
  | some (va, some (_, wd)) =>
    some ((match RV64_Arch_Model.xlatPA m (BitVec.ofNat 64 va) (LIFTRV64Sail.Run.accOf i) with
      | .Ok pa => pa.toNat | .Err _ => va), wd)
  | some (va, none) =>
    match i with
    | .AMO _ _ _ _ _ wd _ =>
      some ((match RV64_Arch_Model.xlatPA m (BitVec.ofNat 64 va) .ReadWrite with | .Ok pa => pa.toNat | .Err _ => va), wd)
    | _ => none
  | none => none

/-- The byte `k` is one an instruction may write (`footOf`). -/
def inFoot (m : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.Instr) (k : Nat) : Prop :=
  match footOf m i with
  | some (pa, wd) => pa ≤ k ∧ k < pa + wd
  | none => False

theorem okWF_zero_iff (S : Nat → Prop) (m : RV64_Arch_Model.Machine) (x : BitVec 64) : okWF S m 0 x ↔ True :=
  ⟨fun _ => trivial, fun _ => Or.inl rfl⟩

/-- A store's (or SC's) write lies in its bytes. -/
theorem okWF_store {m a : RV64_Arch_Model.Machine} {i : RV64_Arch_Model.Instr} {X X' : BitVec 64} {n v : Nat}
    (hm : LIFTRV64Sail.Run.memOf a i = some (X'.toNat, some (v, n))) (hX : X' = X)
    (ha : LIFTRV64Sail.Run.accOf i = .Write) (hx : RV64_Arch_Model.xlatPA m X .Write = RV64_Arch_Model.xlatPA a X .Write) :
    okWF (inFoot a i) m n X := by
  subst hX
  refine Or.inr fun pa hp j hj => ?_
  simp only [inFoot, footOf, hm, ha, BitVec.ofNat_toNat, BitVec.setWidth_eq, ← hx, hp]
  omega

/-- An AMO's write lies in its bytes. -/
theorem okWF_amo {m a : RV64_Arch_Model.Machine} {op : RV64_Arch_Model.amoop} {aq rl : Bool} {rs2 rs1 rd : BitVec 5} {n : Nat}
    {X pa : BitVec 64} (hX : RV64_Arch_Model.rX_bits a rs1 = X)
    (hpa : RV64_Arch_Model.xlatPA a X .ReadWrite = .Ok pa) (hx : RV64_Arch_Model.xlatPA m X .Write = .Ok pa) :
    okWF (inFoot a (.AMO op aq rl rs2 rs1 n rd)) m n X := by
  subst hX
  refine Or.inr fun pa' hp j hj => ?_
  rw [hx] at hp
  cases hp
  simp only [inFoot, footOf, LIFTRV64Sail.Run.memOf, BitVec.ofNat_toNat, BitVec.setWidth_eq, hpa]
  omega

theorem sext_setWidth12 {n : Nat} (y : BitVec n) (hn : n < 12) :
    (y.setWidth 12).signExtend 64 = y.setWidth 64 := by
  have hmsb : (y.setWidth 12).msb = false := by
    rw [BitVec.msb_eq_getLsbD_last, BitVec.getLsbD_setWidth]
    simp only [Nat.reduceSub, Nat.reduceLT, decide_true, Bool.true_and]
    exact BitVec.getLsbD_of_ge y 11 (by omega)
  rw [BitVec.signExtend_eq_setWidth_of_msb_false hmsb]
  apply BitVec.eq_of_getLsbD_eq
  intro j hj
  simp only [BitVec.getLsbD_setWidth]
  by_cases h : j < 12
  · simp [h]
  · simp [h, BitVec.getLsbD_of_ge y j (by omega)]

theorem frame_noStore {i : RV64_Arch_Model.Instr} {Γ : List Ty} {t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ}
    {env : Env Γ} (h : noStore t = true) :
    ∀ k, ¬ inFoot a i k → (t.run archIface env a).2.mem k = a.mem k := fun k _ => by
  show (t.exec archIface a env a).2.mem k = a.mem k
  rw [exec_mem_noStore env t a h]

theorem frame_of_acc {i : RV64_Arch_Model.Instr} {Γ : List Ty} {t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ}
    {env : Env Γ}
    (h : t.AccessOKG archIface (fun _ _ _ => True) (okWF (inFoot a i)) (fun _ => true) (fun _ => true)
      (fun _ _ _ => True) a env a) :
    ∀ k, ¬ inFoot a i k → (t.run archIface env a).2.mem k = a.mem k :=
  fun k hk => exec_mem_frame (inFoot a i) env t a h k hk

/-- An AMO whose fix-up before the term is idle and whose address is aligned: its `ReadWrite` translation succeeds, and
on its fill a translation for a write gives the same physical address (`translateAddr_rw_fill`). -/
theorem amoPre_pa {a : RV64_Arch_Model.Machine} {op : RV64_Arch_Model.amoop} {aq rl : Bool} {rs2 rs1 rd : BitVec 5} {w : Nat}
    (h : RV64_Arch_Model.amoPre a (.AMO op aq rl rs2 rs1 w rd) = none)
    (hal : (RV64_Arch_Model.rX_bits a rs1).toNat % w = 0) : ∃ pa,
    RV64_Arch_Model.xlatPA a (RV64_Arch_Model.rX_bits a rs1) .ReadWrite = .Ok pa ∧
      RV64_Arch_Model.xlatPA (RV64_Arch_Model.xlatFill a (RV64_Arch_Model.rX_bits a rs1) .ReadWrite) (RV64_Arch_Model.rX_bits a rs1)
        .Write = .Ok pa := by
  simp only [RV64_Arch_Model.amoPre, hal, beq_self_eq_true, ite_true] at h
  cases hx : RV64_Arch_Model.xlatPA a (RV64_Arch_Model.rX_bits a rs1) .ReadWrite with
  | Err e => rw [hx] at h; cases h
  | Ok pa =>
    exact ⟨pa, rfl, by simp only [RV64_Arch_Model.xlatPA, (translateAddr_rw_fill a _ pa hx).2]⟩

/-- The alignment test of an AMO's term (`x % w = 0` on 64-bit words) is `amoPre`'s (on numbers). -/
theorem amo_al {x : BitVec 64} {w : Nat} (h : x % BitVec.ofNat 64 w = 0#64) (hw : w < 2 ^ 64) : x.toNat % w = 0 := by
  have := congrArg BitVec.toNat h
  rw [BitVec.toNat_umod, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hw] at this
  simpa using this

/-- An instruction that is not an AMO has no fix-up before its term. -/
theorem amoPre_of_not {a : RV64_Arch_Model.Machine} {i : RV64_Arch_Model.Instr} (h : i.isAMO = false) :
    RV64_Arch_Model.amoPre a i = none := by
  cases i <;> first | rfl | simp [RV64_Arch_Model.Instr.isAMO] at h

set_option hygiene false in
/-- The frame of a row: a term with no store; a store's; an SC's (its probe's fill, then the write); an AMO's (the
`ReadWrite` fill, then the write at its physical address, from the idle fix-up `hpre` and the alignment the term
checks). -/
macro "frame_row" : tactic => `(tactic| first
  | exact frame_noStore rfl
  | (apply frame_of_acc
     dsimp only
     isem_unfold
     simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, okWF_zero_iff,
       sext_setWidth12]
     try intros
     exact okWF_store rfl (by simp [LIFTRV64Sail.Run.creg, sext_setWidth12]) rfl rfl)
  | (apply frame_of_acc
     dsimp only
     isem_unfold
     simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, okWF_zero_iff,
       LIFTRV64Sail.ISem.archWrCsr, LIFTRV64Sail.ISem.resValidCsr, LIFTRV64Sail.ISem.resAddrCsr,
       LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr,
       LIFTRV64Sail.ISem.sretCsr, LIFTRV64Sail.ISem.sfenceCsr]
     intro _ s' hs'
     obtain rfl := wr0_fill hs'
     try intros
     exact okWF_store rfl rfl rfl (by simp [xlatPA_fill_eq, xlatPA_resv, xlatPA_resa]))
  | (apply frame_of_acc
     dsimp only
     isem_unfold
     simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, okWF_zero_iff,
       LIFTRV64Sail.ISem.archWrCsr, LIFTRV64Sail.ISem.resValidCsr, LIFTRV64Sail.ISem.resAddrCsr,
       LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr,
       LIFTRV64Sail.ISem.sretCsr, LIFTRV64Sail.ISem.sfenceCsr]
     intro hal
     obtain ⟨pa, hpa, h2⟩ := amoPre_pa hpre (amo_al hal (by decide))
     try intros
     exact okWF_amo rfl hpa h2))

variable {a : RV64_Arch_Model.Machine}

theorem semOf0_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf0 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf0_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf0 i = some x) : storeLast x.t = true := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf1_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf1 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf1_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf1 i = some x) : storeLast x.t = true := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf2_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf2 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf2_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf2 i = some x) : storeLast x.t = true := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf3_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf3 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf3_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf3 i = some x) : storeLast x.t = true := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf4_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf4 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf4_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf4 i = some x) : storeLast x.t = true := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf5_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf5 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf5_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf5 i = some x) : storeLast x.t = true := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf6_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf6 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf6_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf6 i = some x) : storeLast x.t = true := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf7_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf7 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf7_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf7 i = some x) : storeLast x.t = true := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf8_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf8 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf8_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf8 i = some x) : storeLast x.t = true := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf9_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf9 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf9_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf9 i = some x) : storeLast x.t = true := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf10_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf10 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf10_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf10 i = some x) : storeLast x.t = true := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf11_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf11 i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf11 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf11_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf11 i = some x) : storeLast x.t = true := by
  unfold semOf11 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOfC_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOfC i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOfC_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOfC i = some x) : storeLast x.t = true := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf_frame {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hpre : RV64_Arch_Model.amoPre a i = none) (hx : semOf i = some x) :
    ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf at hx
  rcases orElse_some hx with hx | hx; · exact semOf0_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf1_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf2_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf3_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf4_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf5_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf6_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf7_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf8_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf9_frame hpre hx
  rcases orElse_some hx with hx | hx; · exact semOf10_frame hpre hx
  exact semOf11_frame hpre hx

theorem semOf_storeLast {i : RV64_Arch_Model.Instr} {x : Inst isemSig64 RV64_Arch_Model.ExceptionType}
    (hx : semOf i = some x) : storeLast x.t = true := by
  unfold semOf at hx
  rcases orElse_some hx with hx | hx; · exact semOf0_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf1_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf2_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf3_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf4_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf5_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf6_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf7_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf8_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf9_storeLast hx
  rcases orElse_some hx with hx | hx; · exact semOf10_storeLast hx
  exact semOf11_storeLast hx

/-- **An instruction changes memory only at its bytes** (`inFoot`), for every machine and every instruction: an AMO's
fix-up before the term changes nothing, and otherwise the term's writes lie in the bytes (`semOf_frame`,
`semOfC_frame`). -/
theorem execute_frame_all (a : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.Instr) :
    ∀ k, ¬ inFoot a i k → (RV64_Arch_Model.execute a i).2.mem k = a.mem k := by
  intro k hk
  unfold RV64_Arch_Model.execute
  cases hx : semOf i with
  | some x =>
    dsimp only
    split
    · cases hp : RV64_Arch_Model.amoPre a i with
      | some r => rfl
      | none => exact semOf_frame hp hx k hk
    · next hA => exact semOf_frame (amoPre_of_not (by simpa using hA)) hx k hk
  | none =>
    dsimp only
    cases hc : semOfC i with
    | some x => exact semOfC_frame hc k hk
    | none => rfl

theorem toResult_retire {o : Outcome RV64_Arch_Model.ExceptionType 64} (h : toResult o = .Retire_Success) :
    o = .retire := by
  cases o <;> simp_all [toResult]

theorem amoFault_retire (i : RV64_Arch_Model.Instr) : RV64_Arch_Model.amoFault i .Retire_Success = .Retire_Success := rfl

/-- **An instruction that does not retire changes no memory**: every term's stores come last (`storeLast`), a store that
faults writes nothing, and an AMO's fix-up that traps leaves the machine. -/
theorem execute_nonret {i : RV64_Arch_Model.Instr} (hr : (RV64_Arch_Model.execute a i).1 ≠ .Retire_Success) :
    (RV64_Arch_Model.execute a i).2.mem = a.mem := by
  revert hr
  unfold RV64_Arch_Model.execute
  cases hx : semOf i with
  | some x =>
    dsimp only
    split
    · cases RV64_Arch_Model.amoPre a i with
      | some r => intro _; rfl
      | none =>
        intro hr
        refine exec_nonret_mem x.env x.t a (semOf_storeLast hx) (fun ho => hr ?_)
        show RV64_Arch_Model.amoFault i (toResult (x.t.exec archIface a x.env a).1) = _
        rw [ho]; rfl
    · intro hr
      refine exec_nonret_mem x.env x.t a (semOf_storeLast hx) (fun ho => hr ?_)
      show toResult (x.t.exec archIface a x.env a).1 = _
      rw [ho]; rfl
  | none =>
    dsimp only
    cases hc : semOfC i with
    | some x =>
      intro hr
      refine exec_nonret_mem x.env x.t a (semOfC_storeLast hc) (fun ho => hr ?_)
      show toResult (x.t.exec archIface a x.env a).1 = _
      rw [ho]; rfl
    | none => intro _; rfl

/-! ## Memory at and above 2^32 -/

/-- A write to memory writes RAM or ROM only (`within_phys_mem`), all below 2^32; an MMIO write changes no memory. -/
theorem mem_write_value_high (m : RV64_Arch_Model.Machine) (pa : BitVec 64) (n : Nat) (v : BitVec (8 * n)) (k : Nat)
    (hk : 2 ^ 32 ≤ k) : (RV64_Arch_Model.mem_write_value m pa n v).2.mem k = m.mem k := by
  unfold RV64_Arch_Model.mem_write_value RV64_Arch_Model.checked_mem_write
  split
  · rw [mmio_write_mem]
  · split
    · next hp =>
      refine writeBytes_frame n m.mem pa.toNat v k (Or.inr ?_)
      simp only [RV64_Arch_Model.within_phys_mem, Bool.or_eq_true, Bool.and_eq_true, decide_eq_true_eq] at hp
      simp only [RV64_Arch_Model.plat_ram_base, RV64_Arch_Model.plat_ram_size, RV64_Arch_Model.plat_rom_base,
        RV64_Arch_Model.plat_rom_size] at hp
      omega
    · rfl

/-- **A data write changes no memory at or above 2^32.** -/
theorem archWrMem_high (m : RV64_Arch_Model.Machine) (n : Nat) (x : BitVec 64) (v : BitVec (8 * n)) (k : Nat)
    (hk : 2 ^ 32 ≤ k) : (archWrMem m n x v).2.mem k = m.mem k := by
  rw [archWrMem_snd]
  rcases hT : RV64_Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  obtain ⟨t, rfl⟩ := xlat_frame_of hT
  cases r with
  | Err e => rfl
  | Ok pa =>
    dsimp only
    split
    · rfl
    · exact mem_write_value_high _ pa n v k hk

/-- **A term changes no memory at or above 2^32.** -/
theorem exec_mem_high {a0 : RV64_Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ) (m : RV64_Arch_Model.Machine) (k : Nat), 2 ^ 32 ≤ k →
    (t.exec archIface a0 env m).2.mem k = m.mem k
  | _, _, .ret, _, _, _ => rfl
  | _, _, .trap _ _, _, _, _ => rfl
  | _, env, .wreg r x k, m, j, hj =>
    (exec_mem_high env k _ j hj).trans (congrArg (fun f : LIFT.Mem => f j) (wX_bits_mem _ _ _))
  | _, env, .setpc x k, m, j, hj => exec_mem_high env k _ j hj
  | _, env, .wcsr c x k, m, j, hj =>
    (exec_mem_high env k _ j hj).trans (congrArg (fun f : LIFT.Mem => f j) (archWrCsr_mem _ _ _))
  | _, env, .ite c x y, m, j, hj => by
    simp only [Stmt.exec]
    split
    · exact exec_mem_high env x m j hj
    · exact exec_mem_high env y m j hj
  | _, env, .load n x k, m, j, hj => by
    simp only [Stmt.exec]
    split
    · exact exec_mem_high _ k m j hj
    · rfl
  | _, env, .store n x v k, m, j, hj => by
    have hw : (archIface.wrMem m n (x.eval archIface env a0) (v.eval archIface env a0)).2.mem j = m.mem j :=
      archWrMem_high m n _ _ j hj
    simp only [Stmt.exec]
    rcases he : archIface.wrMem m n (x.eval archIface env a0) (v.eval archIface env a0) with ⟨o, m'⟩
    rw [he] at hw
    cases o with
    | none => exact (exec_mem_high env k m' j hj).trans hw
    | some e => exact hw
  | _, env, .rdcsr c k, m, j, hj => exec_mem_high _ k m j hj
  | _, env, .wrcsr c x k, m, j, hj =>
    (exec_mem_high env k _ j hj).trans (congrArg (fun f : LIFT.Mem => f j) (archWrCsr_mem _ _ _))
  | _, env, .xret k, m, j, hj =>
    (exec_mem_high _ k _ j hj).trans (congrArg (fun f : LIFT.Mem => f j) (exception_handler_mem _ _ _ _))
  | _, _, .illegal, _, _, _ => rfl
  | _, _, .wait, _, _, _ => rfl
  | _, _, .trapAt _ _, _, _, _ => rfl

/-- **An instruction changes no memory at or above 2^32.** -/
theorem execute_high (a : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.Instr) (k : Nat) (hk : 2 ^ 32 ≤ k) :
    (RV64_Arch_Model.execute a i).2.mem k = a.mem k := by
  unfold RV64_Arch_Model.execute
  cases hx : semOf i with
  | some x =>
    dsimp only
    split
    · cases RV64_Arch_Model.amoPre a i with
      | some r => rfl
      | none => exact exec_mem_high (a0 := a) x.env x.t a k hk
    · exact exec_mem_high (a0 := a) x.env x.t a k hk
  | none =>
    dsimp only
    cases hc : semOfC i with
    | some x => exact exec_mem_high (a0 := a) x.env x.t a k hk
    | none => rfl

/-! ## The fetch -/

theorem mem_read_inc (m : RV64_Arch_Model.Machine) (b : Bool) (t : RV64_Arch_Model.AccessType) (p : BitVec 64) (n : Nat) :
    RV64_Arch_Model.mem_read { m with minstret_increment := b } t p n = RV64_Arch_Model.mem_read m t p n := rfl

/-- The fetch does not read `minstret_increment`. -/
theorem fetch_inc (m : RV64_Arch_Model.Machine) (b : Bool) :
    RV64_Arch_Model.fetch { m with minstret_increment := b } =
      ((RV64_Arch_Model.fetch m).1, { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }) := by
  have hx : SameX m { m with minstret_increment := b } := ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩
  have hz : RV64_Arch_Model.currentlyEnabled { m with minstret_increment := b } .Ext_Zca =
      RV64_Arch_Model.currentlyEnabled m .Ext_Zca := rfl
  unfold RV64_Arch_Model.fetch
  simp only [hz]
  split
  · rfl
  · rw [translateAddr_congr hx]
    rcases hT : RV64_Arch_Model.translateAddr m m.pc .InstructionFetch with ⟨r1, m1⟩
    obtain ⟨t1, rfl⟩ := xlat_frame_of hT
    cases r1 with
    | Err e => rfl
    | Ok p =>
      dsimp only
      have hm : RV64_Arch_Model.mem_read { m with minstret_increment := b, tlb := t1 } .InstructionFetch p 2 =
          RV64_Arch_Model.mem_read { m with tlb := t1 } .InstructionFetch p 2 := rfl
      rw [hm]
      cases RV64_Arch_Model.mem_read { m with tlb := t1 } .InstructionFetch p 2 with
      | Err e => rfl
      | Ok ilo =>
        dsimp only
        split
        · rfl
        · have hx2 : SameX { m with tlb := t1 } { m with minstret_increment := b, tlb := t1 } :=
            ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩
          rw [translateAddr_congr hx2]
          rcases hT2 : RV64_Arch_Model.translateAddr { m with tlb := t1 } (m.pc + 2#64) .InstructionFetch with ⟨r2, m2⟩
          obtain ⟨t2, rfl⟩ := xlat_frame_of hT2
          cases r2 with
          | Err e => rfl
          | Ok p2 =>
            dsimp only
            have hm2 : RV64_Arch_Model.mem_read { m with minstret_increment := b, tlb := t2 } .InstructionFetch p2 2 =
                RV64_Arch_Model.mem_read { m with tlb := t2 } .InstructionFetch p2 2 := rfl
            rw [hm2]
            cases RV64_Arch_Model.mem_read { m with tlb := t2 } .InstructionFetch p2 2 <;> rfl


/-- A compressed parcel's low two bits are not 0b11: the fetch returns a parcel only when it is compressed. -/
theorem fetch_rvc {h16 : BitVec 16} (hf : (RV64_Arch_Model.fetch a).1 = .F_RVC h16) : RV64_Arch_Model.isRVC h16 = true := by
  unfold RV64_Arch_Model.fetch at hf
  split at hf
  · simp at hf
  · rcases h1 : RV64_Arch_Model.translateAddr a a.pc .InstructionFetch with ⟨r1, m1⟩
    rw [h1] at hf
    cases r1 with
    | Err e => simp at hf
    | Ok p1 =>
      simp only at hf
      cases h2 : RV64_Arch_Model.mem_read m1 .InstructionFetch p1 2 with
      | Err e => rw [h2] at hf; simp at hf
      | Ok ilo =>
        rw [h2] at hf
        simp only at hf
        by_cases hr : RV64_Arch_Model.isRVC ilo = true
        · rw [ite_eq_left hr] at hf
          simp only [RV64_Arch_Model.FetchResult.F_RVC.injEq] at hf
          subst hf; exact hr
        · rw [ite_eq_right hr] at hf
          rcases h3 : RV64_Arch_Model.translateAddr m1 (m1.pc + 2#64) .InstructionFetch with ⟨r2, m2⟩
          rw [h3] at hf
          cases r2 with
          | Err e => simp at hf
          | Ok p2 =>
            simp only at hf
            cases h4 : RV64_Arch_Model.mem_read m2 .InstructionFetch p2 2 with
            | Err e => rw [h4] at hf; simp at hf
            | Ok ihi => rw [h4] at hf; simp at hf

theorem low_of_append (ihi ilo : BitVec 16) (hr : ¬ RV64_Arch_Model.isRVC ilo = true) :
    (ihi ++ ilo).extractLsb 1 0 = 0b11#2 := by
  simp only [RV64_Arch_Model.isRVC, Bool.not_eq_true', Bool.not_eq_eq_eq_not, Bool.not_true, beq_eq_false_iff_ne, ne_eq,
    Decidable.not_not, beq_iff_eq] at hr
  rw [← hr]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_extractLsb, BitVec.getLsbD_append]
  have h16 : i < 16 := by omega
  simp [h16]

/-- A 32-bit instruction's low two bits are 0b11: the fetch returns a word only when its low parcel is not
compressed. -/
theorem fetch_base_low {w : BitVec 32} (hf : (RV64_Arch_Model.fetch a).1 = .F_Base w) : w.extractLsb 1 0 = 0b11#2 := by
  unfold RV64_Arch_Model.fetch at hf
  split at hf
  · simp at hf
  · rcases h1 : RV64_Arch_Model.translateAddr a a.pc .InstructionFetch with ⟨r1, m1⟩
    rw [h1] at hf
    cases r1 with
    | Err e => simp at hf
    | Ok p1 =>
      simp only at hf
      cases h2 : RV64_Arch_Model.mem_read m1 .InstructionFetch p1 2 with
      | Err e => rw [h2] at hf; simp at hf
      | Ok ilo =>
        rw [h2] at hf
        simp only at hf
        by_cases hr : RV64_Arch_Model.isRVC ilo = true
        · rw [ite_eq_left hr] at hf; simp at hf
        · rw [ite_eq_right hr] at hf
          rcases h3 : RV64_Arch_Model.translateAddr m1 (m1.pc + 2#64) .InstructionFetch with ⟨r2, m2⟩
          rw [h3] at hf
          cases r2 with
          | Err e => simp at hf
          | Ok p2 =>
            simp only at hf
            cases h4 : RV64_Arch_Model.mem_read m2 .InstructionFetch p2 2 with
            | Err e => rw [h4] at hf; simp at hf
            | Ok ihi =>
              rw [h4] at hf
              simp only [RV64_Arch_Model.FetchResult.F_Base.injEq] at hf
              subst hf
              exact low_of_append _ _ hr

end LIFTRV64Sail.Sail_Bridge
