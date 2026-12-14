/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the runner's page table holds the machine's memory

The program runner's loop (`Run.run`, the loop `lift_run64` runs) folds each retired store's bytes into a page table
and gives the machine the table's memory again (`Run.fold`). This module proves that the fold keeps the memory for
every step of the class (`fold_step`), so the run theorem over `Run.run` (`RunEnd.lean`) needs no per-step fold
hypothesis. Three parts, on `Arch_Model`'s side alone:
- **The page table** (namespace `LIFTRV64Sail.Run`): every page holds 4096 bytes (`PagesOK`, `pagesOfImage_ok`), and
  after `setPages` the table's bytes are the written ones on `[pa, pa + n)` and the old ones elsewhere
  (`setPages_spec`: a `ByteArray` get after set, `Std.HashMap` get after insert).
- **A step changes memory only at the bytes the fold writes** (`try_step_frame`): the handlers, the fetch, the clock and
  the CSR file write no memory (`*_mem`); a write writes only its bytes at its physical address (`archWrMem_frame`); a
  term writes only where its stores do (`exec_mem_frame`, with `Stmt.AccessOKG` and the store predicate `okWF`); each
  row's stores are at the bytes `Run.fold` computes for the instruction (`footOf`, the tables' `semOf*_frame`: a store's
  and SC's at the translation for a write, an AMO's at its `ReadWrite` translation, whose write after the fill lands
  there, `translateAddr_rw_fill`); an instruction that does not retire writes no memory (every store comes last in its
  term, `storeLast`, and a store that faults writes nothing: `execute_nonret`); the fold decodes and locates the
  instruction as the step does (`fold_eq`, `foldFoot`, `fetch_inc`, `rvc_zext`, `rvc_base`).
- **The fold** (`fold_step`): from a table whose memory is the machine's, the fold after a step of the class holds the
  step's memory, and the table after it is again the folded machine's memory.

Built by lake only: it imports the Sail model (through the class `StepOK64`).
-/
import LIFTRV64Sail.Sail_Bridge.StepRun
import LIFTRV64Sail.Run

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Run

/-! ## The page table -/

/-- Every page of the table holds 4096 bytes. -/
def PagesOK (pages : Std.HashMap Nat ByteArray) : Prop :=
  ∀ (p : Nat) (pg : ByteArray), pages[p]? = some pg → pg.size = 4096

/-- A fresh page: 4096 zero bytes. -/
abbrev freshPage : ByteArray := ByteArray.mk (Array.replicate 4096 0)

/-- One byte into the page table, as `pagesOfImage` and `setPages` put it. -/
def setByte (t : Std.HashMap Nat ByteArray) (a : Nat) (b : UInt8) : Std.HashMap Nat ByteArray :=
  t.insert (a / 4096) ((t.getD (a / 4096) freshPage).set! (a % 4096) b)

theorem setPages_eq (pages : Std.HashMap Nat ByteArray) (mem : LIFT.Mem) (pa n : Nat) :
    setPages pages mem pa n =
      (List.range' 0 n).foldl (fun t i => setByte t (pa + i) (mem (pa + i)).toNat.toUInt8) pages := by
  simp [setPages, setByte]

theorem pagesOfImage_eq (img : HDLProof.Run.Image) :
    pagesOfImage img = img.segments.foldl (fun pages seg => (List.range' 0 seg.memsz).foldl
      (fun t i => setByte t (seg.addr + i) (if i < seg.bytes.size then seg.bytes.get! i else 0)) pages) {} := by
  simp [pagesOfImage, setByte]

theorem ba_size_set! (pg : ByteArray) (i : Nat) (b : UInt8) : (pg.set! i b).size = pg.size := by
  cases pg; simp [ByteArray.set!, ByteArray.size]

theorem ba_get!_set!_self (pg : ByteArray) (i : Nat) (b : UInt8) (h : i < pg.size) : (pg.set! i b).get! i = b := by
  cases pg with
  | mk bs =>
    simp only [ByteArray.set!, ByteArray.get!]
    exact Array.getElem!_set!_self bs i b h

theorem ba_get!_set!_ne (pg : ByteArray) (i j : Nat) (b : UInt8) (h : i ≠ j) : (pg.set! i b).get! j = pg.get! j := by
  cases pg with
  | mk bs =>
    simp only [ByteArray.set!, ByteArray.get!]
    exact Array.getElem!_set!_ne bs i j b h

theorem freshPage_size : freshPage.size = 4096 := by simp [ByteArray.size]

theorem freshPage_get! (i : Nat) : freshPage.get! i = 0 := by
  simp only [ByteArray.get!]
  by_cases h : i < 4096
  · simp [h]
  · simp [h]; rfl

theorem getD_size {t : Std.HashMap Nat ByteArray} (ht : PagesOK t) (p : Nat) : (t.getD p freshPage).size = 4096 := by
  rw [Std.HashMap.getD_eq_getD_getElem?]
  cases h : t[p]? with
  | none => exact freshPage_size
  | some pg => exact ht p pg h

theorem setByte_ok {t : Std.HashMap Nat ByteArray} (ht : PagesOK t) (a : Nat) (b : UInt8) : PagesOK (setByte t a b) := by
  intro p pg hp
  simp only [setByte, Std.HashMap.getElem?_insert] at hp
  split at hp
  · cases hp; rw [ba_size_set!, getD_size ht]
  · exact ht p pg hp

/-- The memory of a table, one byte. -/
theorem memOfPages_get (t : Std.HashMap Nat ByteArray) (k : Nat) :
    memOfPages t k = BitVec.ofNat 8 ((t.getD (k / 4096) freshPage).get! (k % 4096)).toNat := by
  simp only [memOfPages, Std.HashMap.get?_eq_getElem?, Std.HashMap.getD_eq_getD_getElem?]
  cases t[k / 4096]? with
  | none => simp [freshPage_get!]
  | some pg => rfl

theorem memOfPages_setByte {t : Std.HashMap Nat ByteArray} (ht : PagesOK t) (a : Nat) (b : UInt8) (k : Nat) :
    memOfPages (setByte t a b) k = if k = a then BitVec.ofNat 8 b.toNat else memOfPages t k := by
  rw [memOfPages_get, memOfPages_get]
  simp only [setByte, Std.HashMap.getD_insert]
  by_cases hp : a / 4096 = k / 4096
  · have hp' : (a / 4096 == k / 4096) = true := by simp [hp]
    simp only [hp', ite_true]
    by_cases hk : k = a
    · subst hk
      rw [ba_get!_set!_self _ _ _ (by rw [getD_size ht]; omega)]
      simp
    · have hne : a % 4096 ≠ k % 4096 := by omega
      rw [ba_get!_set!_ne _ _ _ _ hne, hp]
      simp [hk]
  · have hp' : (a / 4096 == k / 4096) = false := by simp [hp]
    have hk : k ≠ a := by intro h; subst h; exact hp rfl
    simp [hp', hk]

theorem bv8_roundtrip (x : BitVec 8) : BitVec.ofNat 8 x.toNat.toUInt8.toNat = x := by
  apply BitVec.eq_of_toNat_eq
  simp

/-- **The page table's bytes after `setPages`**: the bytes `[pa, pa + n)` of `mem`, the table's elsewhere; every page
still 4096 bytes. -/
theorem setPages_spec {pages : Std.HashMap Nat ByteArray} (hp : PagesOK pages) (mem : LIFT.Mem) (pa : Nat) :
    ∀ n, PagesOK (setPages pages mem pa n) ∧
      ∀ k, memOfPages (setPages pages mem pa n) k = if pa ≤ k ∧ k < pa + n then mem k else memOfPages pages k := by
  intro n
  induction n with
  | zero =>
    refine ⟨by simpa [setPages_eq] using hp, fun k => ?_⟩
    simp [setPages_eq]
    omega
  | succ n ih =>
    rw [setPages_eq, List.range'_1_concat, List.foldl_append, ← setPages_eq]
    simp only [List.foldl_cons, List.foldl_nil, Nat.zero_add]
    refine ⟨setByte_ok ih.1 _ _, fun k => ?_⟩
    rw [memOfPages_setByte ih.1, ih.2]
    by_cases hk : k = pa + n
    · subst hk; simp
    · simp only [hk, ite_false]
      by_cases hr : pa ≤ k ∧ k < pa + n
      · simp [hr, show pa ≤ k ∧ k < pa + (n + 1) from ⟨hr.1, by omega⟩]
      · have : ¬ (pa ≤ k ∧ k < pa + (n + 1)) := by omega
        simp [hr, this]

theorem foldl_ok (l : List Nat) (f : Nat → UInt8) (base : Nat) :
    ∀ t, PagesOK t → PagesOK (l.foldl (fun t i => setByte t (base + i) (f i)) t) := by
  induction l with
  | nil => intro t ht; exact ht
  | cons x xs ih => intro t ht; exact ih _ (setByte_ok ht _ _)

/-- **The image's page table has 4096-byte pages.** -/
theorem pagesOfImage_ok (img : HDLProof.Run.Image) : PagesOK (pagesOfImage img) := by
  rw [pagesOfImage_eq]
  rw [← Array.foldl_toList]
  generalize img.segments.toList = segs
  have h0 : PagesOK ({} : Std.HashMap Nat ByteArray) := by
    intro p pg h; simp at h
  revert h0
  generalize ({} : Std.HashMap Nat ByteArray) = t0
  induction segs generalizing t0 with
  | nil => intro h; exact h
  | cons seg segs ih =>
    intro h
    exact ih _ (foldl_ok _ _ _ _ h)

end LIFTRV64Sail.Run

namespace LIFTRV64Sail.Sail_Bridge


open LIFT.ISem
open LIFTRV64Sail.ISem (archIface archRdCsr archWrCsr archRdMem archWrMem isemSig64 archRun toResult semOf semOfC
  semOf0 semOf1 semOf2 semOf3 semOf4 semOf5 semOf6 semOf7 semOf8 semOf9 semOf10 semOf11)

theorem trap_handler_mem (m : Arch_Model.Machine) (d : LIFTRV.Priv) (i : Bool) (c : BitVec 6) (pc : BitVec 64)
    (info : Option (BitVec 64)) : (Arch_Model.trap_handler m d i c pc info).2.mem = m.mem := by
  unfold Arch_Model.trap_handler; split <;> rfl

theorem exception_handler_mem (m : Arch_Model.Machine) (p : LIFTRV.Priv) (ctl : Arch_Model.ctl_result) (pc : BitVec 64) :
    (Arch_Model.exception_handler m p ctl pc).2.mem = m.mem := by
  unfold Arch_Model.exception_handler; split
  · exact trap_handler_mem _ _ _ _ _ _
  · rfl
  · rfl

theorem handle_exception_mem (m : Arch_Model.Machine) (v : BitVec 64) (e : Arch_Model.ExceptionType) :
    (Arch_Model.handle_exception m v e).mem = m.mem := by
  unfold Arch_Model.handle_exception
  dsimp only
  exact exception_handler_mem _ _ _ _

theorem handle_interrupt_mem (m : Arch_Model.Machine) (i : Arch_Model.InterruptType) (p : LIFTRV.Priv) :
    (Arch_Model.handle_interrupt m i p).mem = m.mem := by
  unfold Arch_Model.handle_interrupt
  dsimp only
  exact trap_handler_mem _ _ _ _ _ _

theorem tick_clock_mem (m : Arch_Model.Machine) : (Arch_Model.tick_clock m).mem = m.mem := by
  unfold Arch_Model.tick_clock Arch_Model.clint_dispatch; split <;> rfl

theorem write_CSR_mem (m : Arch_Model.Machine) (c : BitVec 12) (v : BitVec 64) :
    (Arch_Model.write_CSR m c v).2.mem = m.mem := by
  unfold Arch_Model.write_CSR
  split <;> first | rfl | (simp only [Arch_Model.set_mtvec, Arch_Model.set_stvec, Arch_Model.set_xepc]; (try split) <;> rfl)

theorem flush_TLB_mem (m : Arch_Model.Machine) (a : Option (BitVec 16)) (v : Option (BitVec 64)) :
    (Arch_Model.flush_TLB m a v).mem = m.mem := rfl

theorem xlatFill_mem (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    (Arch_Model.xlatFill m v ac).mem = m.mem := (fill_same m v ac).1

theorem archWrCsr_mem (m : Arch_Model.Machine) (c : BitVec 12) (v : BitVec 64) :
    (archWrCsr m c v).mem = m.mem := by
  unfold archWrCsr
  repeat' split
  all_goals first | rfl | exact xlatFill_mem _ _ _ | exact exception_handler_mem _ _ _ _ | exact write_CSR_mem _ _ _

theorem wX_bits_mem (m : Arch_Model.Machine) (r : BitVec 5) (v : BitVec 64) : (Arch_Model.wX_bits m r v).mem = m.mem := by
  unfold Arch_Model.wX_bits; split <;> rfl

theorem xlat_frame_of {m m' : Arch_Model.Machine} {v : BitVec 64} {ac : Arch_Model.AccessType}
    {r : Arch_Model.Result (BitVec 64) Arch_Model.ExceptionType} (h : Arch_Model.translateAddr m v ac = (r, m')) :
    ∃ t, m' = { m with tlb := t } := by
  obtain ⟨t, ht⟩ := translateAddr_frame m v ac
  rw [h] at ht
  exact ⟨t, ht⟩

/-- The fetch changes only the TLB. -/
theorem fetch_frame (m : Arch_Model.Machine) : ∃ t, (Arch_Model.fetch m).2 = { m with tlb := t } := by
  unfold Arch_Model.fetch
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

theorem fetch_mem (m : Arch_Model.Machine) : (Arch_Model.fetch m).2.mem = m.mem := by
  obtain ⟨t, ht⟩ := fetch_frame m
  rw [ht]


/-! ## A write changes memory only at its bytes -/

theorem writeBytes_frame : ∀ (n : Nat) (mem : LIFT.Mem) (a : Nat) (v : BitVec (8 * n)) (k : Nat), (k < a ∨ a + n ≤ k) →
    Arch_Model.writeBytes mem a n v k = mem k
  | 0, mem, a, v, k, _ => rfl
  | n + 1, mem, a, v, k, hk => by
    rw [Arch_Model.writeBytes, writeBytes_frame n _ (a + 1) _ k (by omega)]
    simp only [LIFT.Mem.write]
    rw [ite_eq_right (by omega)]

theorem clint_store_mem (m : Arch_Model.Machine) (pa : BitVec 64) (w : Nat) (d : BitVec (8 * w)) :
    (Arch_Model.clint_store m pa w d).2.mem = m.mem := by
  unfold Arch_Model.clint_store Arch_Model.clint_dispatch
  dsimp only
  repeat' split
  all_goals rfl

theorem htif_store_mem (m : Arch_Model.Machine) (pa : BitVec 64) (w : Nat) (d : BitVec (8 * w)) :
    (Arch_Model.htif_store m pa w d).2.mem = m.mem := by
  unfold Arch_Model.htif_store
  dsimp only
  split <;> rfl

theorem mmio_write_mem (m : Arch_Model.Machine) (pa : BitVec 64) (w : Nat) (d : BitVec (8 * w)) :
    (Arch_Model.mmio_write m pa w d).2.mem = m.mem := by
  unfold Arch_Model.mmio_write
  split
  · exact clint_store_mem _ _ _ _
  · split
    · exact htif_store_mem _ _ _ _
    · rfl

theorem mem_write_value_frame (m : Arch_Model.Machine) (pa : BitVec 64) (n : Nat) (v : BitVec (8 * n)) (k : Nat)
    (hk : k < pa.toNat ∨ pa.toNat + n ≤ k) : (Arch_Model.mem_write_value m pa n v).2.mem k = m.mem k := by
  unfold Arch_Model.mem_write_value Arch_Model.checked_mem_write
  split
  · rw [mmio_write_mem]
  · split
    · exact writeBytes_frame n m.mem pa.toNat v k hk
    · rfl

theorem mem_write_value_err (m : Arch_Model.Machine) (pa : BitVec 64) (n : Nat) (v : BitVec (8 * n))
    {e : Arch_Model.ExceptionType} (he : (Arch_Model.mem_write_value m pa n v).1 = .Err e) :
    (Arch_Model.mem_write_value m pa n v).2.mem = m.mem := by
  revert he
  unfold Arch_Model.mem_write_value Arch_Model.checked_mem_write
  split
  · intro _; rw [mmio_write_mem]
  · split
    · intro he; cases he
    · intro _; rfl

theorem archWrMem_snd (m : Arch_Model.Machine) (n : Nat) (x : BitVec 64) (v : BitVec (8 * n)) :
    (archWrMem m n x v).2 = match Arch_Model.translateAddr m x .Write with
      | (.Err _, m') => m'
      | (.Ok pa, m') => if n == 0 then m' else (Arch_Model.mem_write_value m' pa n v).2 := by
  unfold archWrMem
  rcases Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  cases r with
  | Err e => rfl
  | Ok pa =>
    dsimp only
    split
    · rfl
    · rcases Arch_Model.mem_write_value m' pa n v with ⟨r2, m2⟩
      cases r2 <;> rfl

/-- **A write changes memory only at its bytes**: those at the physical address its translation gives (none when the
translation fails, when it writes no byte, or when it writes an MMIO device). -/
theorem archWrMem_frame (m : Arch_Model.Machine) (n : Nat) (x : BitVec 64) (v : BitVec (8 * n)) (k : Nat)
    (hk : ∀ pa, Arch_Model.xlatPA m x .Write = .Ok pa → n = 0 ∨ k < pa.toNat ∨ pa.toNat + n ≤ k) :
    (archWrMem m n x v).2.mem k = m.mem k := by
  rw [archWrMem_snd]
  rcases hT : Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  obtain ⟨t, rfl⟩ := xlat_frame_of hT
  cases r with
  | Err e => rfl
  | Ok pa =>
    have hp : Arch_Model.xlatPA m x .Write = .Ok pa := by simp [Arch_Model.xlatPA, hT]
    dsimp only
    split
    · rfl
    · next hn =>
      rcases hk pa hp with h0 | hk'
      · subst h0; simp at hn
      · exact mem_write_value_frame _ pa n v k hk'

/-- A write that faults changes no memory. -/
theorem archWrMem_fault (m : Arch_Model.Machine) (n : Nat) (x : BitVec 64) (v : BitVec (8 * n))
    {e : Arch_Model.ExceptionType} (he : (archWrMem m n x v).1 = some e) : (archWrMem m n x v).2.mem = m.mem := by
  revert he
  unfold archWrMem
  rcases hT : Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  obtain ⟨t, rfl⟩ := xlat_frame_of hT
  cases r with
  | Err e => intro _; rfl
  | Ok pa =>
    dsimp only
    split
    · intro he; cases he
    · rcases hw : Arch_Model.mem_write_value { m with tlb := t } pa n v with ⟨r2, m2⟩
      cases r2 with
      | Ok b => intro he; cases he
      | Err e2 =>
        intro _
        have := mem_write_value_err { m with tlb := t } pa n v (e := e2) (by rw [hw])
        rw [hw] at this
        exact this

/-- A write of no byte changes no memory (only its translation's TLB fill). -/
theorem archWrMem_zero_mem (m : Arch_Model.Machine) (x : BitVec 64) (v : BitVec (8 * 0)) :
    (archWrMem m 0 x v).2.mem = m.mem := by
  rw [archWrMem_snd]
  rcases hT : Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  obtain ⟨t, rfl⟩ := xlat_frame_of hT
  cases r <;> rfl

/-! ## A term's memory -/

/-- The term has no store. -/
def noStore : {Γ : List Ty} → Stmt isemSig64 Arch_Model.ExceptionType Γ → Bool
  | _, .store _ _ _ _ => false
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .load _ _ k | _, .rdcsr _ k | _, .wrcsr _ _ k
  | _, .xret k => noStore k
  | _, .ite _ x y => noStore x && noStore y
  | _, .ret | _, .trap _ _ | _, .illegal | _, .wait | _, .trapAt _ _ => true

/-- A term with no store changes no memory. -/
theorem exec_mem_noStore {a0 : Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine), noStore t = true →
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
def pureRet : {Γ : List Ty} → Stmt isemSig64 Arch_Model.ExceptionType Γ → Bool
  | _, .ret => true
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .rdcsr _ k | _, .wrcsr _ _ k => pureRet k
  | _, .ite _ x y => pureRet x && pureRet y
  | _, .trap _ _ | _, .load _ _ _ | _, .store _ _ _ _ | _, .xret _ | _, .illegal | _, .wait | _, .trapAt _ _ => false

theorem exec_pureRet {a0 : Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine), pureRet t = true →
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
def storeLast : {Γ : List Ty} → Stmt isemSig64 Arch_Model.ExceptionType Γ → Bool
  | _, .store n _ _ k => if n == 0 then storeLast k else pureRet k
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .load _ _ k | _, .rdcsr _ k | _, .wrcsr _ _ k
  | _, .xret k => storeLast k
  | _, .ite _ x y => storeLast x && storeLast y
  | _, .ret | _, .trap _ _ | _, .illegal | _, .wait | _, .trapAt _ _ => true

/-- **A term whose stores come last changes no memory unless it retires**: a store that faults writes nothing, and one
that succeeds is followed by statements that retire. -/
theorem exec_nonret_mem {a0 : Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine), storeLast t = true →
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
def okWF (S : Nat → Prop) (m : Arch_Model.Machine) (n : Nat) (x : BitVec 64) : Prop :=
  n = 0 ∨ ∀ pa, Arch_Model.xlatPA m x .Write = .Ok pa → ∀ j, j < n → S (pa.toNat + j)

/-- **A term whose writes lie in `S` changes memory only in `S`.** -/
theorem exec_mem_frame {a0 : Arch_Model.Machine} (S : Nat → Prop) : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine),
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


/-! ## The bytes an instruction writes -/

/-- **The bytes an instruction may write**, as the runner's page-table fold (`Run.fold`) computes them on the machine
`m`: a store's or SC's `[pa, pa + w)` at its translation for a write, an AMO's at its `ReadWrite` translation. -/
def footOf (m : Arch_Model.Machine) (i : Arch_Model.Instr) : Option (Nat × Nat) :=
  match LIFTRV64Sail.Run.memOf m i with
  | some (va, some (_, wd)) =>
    some ((match Arch_Model.xlatPA m (BitVec.ofNat 64 va) (LIFTRV64Sail.Run.accOf i) with
      | .Ok pa => pa.toNat | .Err _ => va), wd)
  | some (va, none) =>
    match i with
    | .AMO _ _ _ _ _ wd _ =>
      some ((match Arch_Model.xlatPA m (BitVec.ofNat 64 va) .ReadWrite with | .Ok pa => pa.toNat | .Err _ => va), wd)
    | _ => none
  | none => none

/-- The byte `k` is one an instruction may write (`footOf`). -/
def inFoot (m : Arch_Model.Machine) (i : Arch_Model.Instr) (k : Nat) : Prop :=
  match footOf m i with
  | some (pa, wd) => pa ≤ k ∧ k < pa + wd
  | none => False

theorem okWF_zero_iff (S : Nat → Prop) (m : Arch_Model.Machine) (x : BitVec 64) : okWF S m 0 x ↔ True :=
  ⟨fun _ => trivial, fun _ => Or.inl rfl⟩

/-- A store's (or SC's) write lies in its bytes. -/
theorem okWF_store {m a : Arch_Model.Machine} {i : Arch_Model.Instr} {X X' : BitVec 64} {n v : Nat}
    (hm : LIFTRV64Sail.Run.memOf a i = some (X'.toNat, some (v, n))) (hX : X' = X)
    (ha : LIFTRV64Sail.Run.accOf i = .Write) (hx : Arch_Model.xlatPA m X .Write = Arch_Model.xlatPA a X .Write) :
    okWF (inFoot a i) m n X := by
  subst hX
  refine Or.inr fun pa hp j hj => ?_
  simp only [inFoot, footOf, hm, ha, BitVec.ofNat_toNat, BitVec.setWidth_eq, ← hx, hp]
  omega

/-- An AMO's write lies in its bytes. -/
theorem okWF_amo {m a : Arch_Model.Machine} {op : Arch_Model.amoop} {aq rl : Bool} {rs2 rs1 rd : BitVec 5} {n : Nat}
    {X pa : BitVec 64} (hX : Arch_Model.rX_bits a rs1 = X)
    (hpa : Arch_Model.xlatPA a X .ReadWrite = .Ok pa) (hx : Arch_Model.xlatPA m X .Write = .Ok pa) :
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

/-- An AMO's physical address: its `ReadWrite` translation's, and its write's after the fill. -/
theorem AmoAccOK.pa {x : BitVec 64} {w : Nat} (hs : AmoAccOK a x w) : ∃ pa,
    Arch_Model.xlatPA a x .ReadWrite = .Ok pa ∧
      Arch_Model.xlatPA (Arch_Model.xlatFill a x .ReadWrite) x .Write = .Ok pa := by
  obtain ⟨-, pa, hpa, -⟩ := hs
  exact ⟨pa, hpa, by simp only [Arch_Model.xlatPA, (translateAddr_rw_fill a x pa hpa).2]⟩

theorem frame_noStore {i : Arch_Model.Instr} {Γ : List Ty} {t : Stmt isemSig64 Arch_Model.ExceptionType Γ}
    {env : Env Γ} (h : noStore t = true) :
    ∀ k, ¬ inFoot a i k → (t.run archIface env a).2.mem k = a.mem k := fun k _ => by
  show (t.exec archIface a env a).2.mem k = a.mem k
  rw [exec_mem_noStore env t a h]

theorem frame_of_acc {i : Arch_Model.Instr} {Γ : List Ty} {t : Stmt isemSig64 Arch_Model.ExceptionType Γ}
    {env : Env Γ}
    (h : t.AccessOKG archIface (fun _ _ _ => True) (okWF (inFoot a i)) (fun _ => true) (fun _ => true)
      (fun _ _ _ => True) a env a) :
    ∀ k, ¬ inFoot a i k → (t.run archIface env a).2.mem k = a.mem k :=
  fun k hk => exec_mem_frame (inFoot a i) env t a h k hk

set_option hygiene false in
/-- The frame of a row: a term with no store; a store's; an SC's (its probe's fill, then the write); an AMO's (the
`ReadWrite` fill, then the write at its physical address). -/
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
  | (have hP := AmoAccOK.pa hs
     obtain ⟨pa, hpa, h2⟩ := hP
     apply frame_of_acc
     dsimp only
     isem_unfold
     simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, okWF_zero_iff,
       LIFTRV64Sail.ISem.archWrCsr, LIFTRV64Sail.ISem.resValidCsr, LIFTRV64Sail.ISem.resAddrCsr,
       LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr,
       LIFTRV64Sail.ISem.sretCsr, LIFTRV64Sail.ISem.sfenceCsr]
     try intros
     exact okWF_amo rfl hpa h2))

variable {a : Arch_Model.Machine}

theorem semOf0_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf0 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf0_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf0 i = some x) : storeLast x.t = true := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf1_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf1 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf1_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf1 i = some x) : storeLast x.t = true := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf2_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf2 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf2_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf2 i = some x) : storeLast x.t = true := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf3_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf3 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf3_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf3 i = some x) : storeLast x.t = true := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf4_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf4 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf4_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf4 i = some x) : storeLast x.t = true := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf5_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf5 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf5_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf5 i = some x) : storeLast x.t = true := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf6_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf6 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf6_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf6 i = some x) : storeLast x.t = true := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf7_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf7 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf7_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf7 i = some x) : storeLast x.t = true := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf8_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf8 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf8_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf8 i = some x) : storeLast x.t = true := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf9_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf9 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf9_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf9 i = some x) : storeLast x.t = true := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf10_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf10 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf10_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf10 i = some x) : storeLast x.t = true := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf11_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf11 i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf11 at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOf11_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOf11 i = some x) : storeLast x.t = true := by
  unfold semOf11 at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOfC_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOfC i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; frame_row)

theorem semOfC_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
    (hx : semOfC i = some x) : storeLast x.t = true := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; rfl)

theorem semOf_frame {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf i = some x) : ∀ k, ¬ inFoot a i k → (x.t.run archIface x.env a).2.mem k = a.mem k := by
  unfold semOf at hx
  rcases orElse_some hx with hx | hx; · exact semOf0_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf1_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf2_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf3_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf4_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf5_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf6_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf7_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf8_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf9_frame hs hx
  rcases orElse_some hx with hx | hx; · exact semOf10_frame hs hx
  exact semOf11_frame hs hx

theorem semOf_storeLast {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType}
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

/-- **An instruction changes memory only at its bytes** (`inFoot`), under its side condition. -/
theorem execute_frame {i : Arch_Model.Instr} (hs : ExecSide a i) :
    ∀ k, ¬ inFoot a i k → (Arch_Model.execute a i).2.mem k = a.mem k := by
  intro k hk
  unfold Arch_Model.execute
  cases hx : semOf i with
  | some x =>
    dsimp only
    split
    · rw [amoPre_of_side hs]; exact semOf_frame hs hx k hk
    · exact semOf_frame hs hx k hk
  | none =>
    dsimp only
    cases hc : semOfC i with
    | some x => exact semOfC_frame hs hc k hk
    | none => rfl

theorem toResult_retire {o : Outcome Arch_Model.ExceptionType 64} (h : toResult o = .Retire_Success) :
    o = .retire := by
  cases o <;> simp_all [toResult]

theorem amoFault_retire (i : Arch_Model.Instr) : Arch_Model.amoFault i .Retire_Success = .Retire_Success := rfl

/-- **An instruction that does not retire changes no memory**: every term's stores come last (`storeLast`), a store that
faults writes nothing, and an AMO's fix-up that traps leaves the machine. -/
theorem execute_nonret {i : Arch_Model.Instr} (hr : (Arch_Model.execute a i).1 ≠ .Retire_Success) :
    (Arch_Model.execute a i).2.mem = a.mem := by
  revert hr
  unfold Arch_Model.execute
  cases hx : semOf i with
  | some x =>
    dsimp only
    split
    · cases Arch_Model.amoPre a i with
      | some r => intro _; rfl
      | none =>
        intro hr
        refine exec_nonret_mem x.env x.t a (semOf_storeLast hx) (fun ho => hr ?_)
        show Arch_Model.amoFault i (toResult (x.t.exec archIface a x.env a).1) = _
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

/-! ## The step -/

theorem mem_read_inc (m : Arch_Model.Machine) (b : Bool) (t : Arch_Model.AccessType) (p : BitVec 64) (n : Nat) :
    Arch_Model.mem_read { m with minstret_increment := b } t p n = Arch_Model.mem_read m t p n := rfl

/-- The fetch does not read `minstret_increment`. -/
theorem fetch_inc (m : Arch_Model.Machine) (b : Bool) :
    Arch_Model.fetch { m with minstret_increment := b } =
      ((Arch_Model.fetch m).1, { (Arch_Model.fetch m).2 with minstret_increment := b }) := by
  have hx : SameX m { m with minstret_increment := b } := ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩
  have hz : Arch_Model.currentlyEnabled { m with minstret_increment := b } .Ext_Zca =
      Arch_Model.currentlyEnabled m .Ext_Zca := rfl
  unfold Arch_Model.fetch
  simp only [hz]
  split
  · rfl
  · rw [translateAddr_congr hx]
    rcases hT : Arch_Model.translateAddr m m.pc .InstructionFetch with ⟨r1, m1⟩
    obtain ⟨t1, rfl⟩ := xlat_frame_of hT
    cases r1 with
    | Err e => rfl
    | Ok p =>
      dsimp only
      have hm : Arch_Model.mem_read { m with minstret_increment := b, tlb := t1 } .InstructionFetch p 2 =
          Arch_Model.mem_read { m with tlb := t1 } .InstructionFetch p 2 := rfl
      rw [hm]
      cases Arch_Model.mem_read { m with tlb := t1 } .InstructionFetch p 2 with
      | Err e => rfl
      | Ok ilo =>
        dsimp only
        split
        · rfl
        · have hx2 : SameX { m with tlb := t1 } { m with minstret_increment := b, tlb := t1 } :=
            ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩
          rw [translateAddr_congr hx2]
          rcases hT2 : Arch_Model.translateAddr { m with tlb := t1 } (m.pc + 2#64) .InstructionFetch with ⟨r2, m2⟩
          obtain ⟨t2, rfl⟩ := xlat_frame_of hT2
          cases r2 with
          | Err e => rfl
          | Ok p2 =>
            dsimp only
            have hm2 : Arch_Model.mem_read { m with minstret_increment := b, tlb := t2 } .InstructionFetch p2 2 =
                Arch_Model.mem_read { m with tlb := t2 } .InstructionFetch p2 2 := rfl
            rw [hm2]
            cases Arch_Model.mem_read { m with tlb := t2 } .InstructionFetch p2 2 <;> rfl


/-- A compressed parcel's low two bits are not 0b11: the fetch returns a parcel only when it is compressed. -/
theorem fetch_rvc {h16 : BitVec 16} (hf : (Arch_Model.fetch a).1 = .F_RVC h16) : Arch_Model.isRVC h16 = true := by
  unfold Arch_Model.fetch at hf
  split at hf
  · simp at hf
  · rcases h1 : Arch_Model.translateAddr a a.pc .InstructionFetch with ⟨r1, m1⟩
    rw [h1] at hf
    cases r1 with
    | Err e => simp at hf
    | Ok p1 =>
      simp only at hf
      cases h2 : Arch_Model.mem_read m1 .InstructionFetch p1 2 with
      | Err e => rw [h2] at hf; simp at hf
      | Ok ilo =>
        rw [h2] at hf
        simp only at hf
        by_cases hr : Arch_Model.isRVC ilo = true
        · rw [ite_eq_left hr] at hf
          simp only [Arch_Model.FetchResult.F_RVC.injEq] at hf
          subst hf; exact hr
        · rw [ite_eq_right hr] at hf
          rcases h3 : Arch_Model.translateAddr m1 (m1.pc + 2#64) .InstructionFetch with ⟨r2, m2⟩
          rw [h3] at hf
          cases r2 with
          | Err e => simp at hf
          | Ok p2 =>
            simp only at hf
            cases h4 : Arch_Model.mem_read m2 .InstructionFetch p2 2 with
            | Err e => rw [h4] at hf; simp at hf
            | Ok ihi => rw [h4] at hf; simp at hf

theorem toNat_and3 (x : Nat) : x &&& 3 = x % 4 := Nat.and_two_pow_sub_one_eq_mod x 2

theorem low2_toNat {n : Nat} (x : BitVec n) : (x.extractLsb 1 0).toNat = x.toNat % 4 := by
  simp [BitVec.extractLsb_toNat, Nat.shiftRight_zero]

/-- A compressed parcel, widened to the step's word, is a parcel for the fold (`Run.fold`'s test). -/
theorem rvc_zext (h16 : BitVec 16) (hr : Arch_Model.isRVC h16 = true) :
    ((h16.zeroExtend 32).toNat < 0x10000 && (h16.zeroExtend 32).toNat &&& 3 != 3) = true := by
  have hl := low2_toNat h16
  simp only [Arch_Model.isRVC, Bool.not_eq_true', beq_eq_false_iff_ne, ne_eq] at hr
  have h3 : h16.toNat % 4 ≠ 3 := by
    intro h; apply hr; apply BitVec.eq_of_toNat_eq; rw [hl, h]; rfl
  have hlt := h16.isLt
  simp only [BitVec.truncate_eq_setWidth, BitVec.toNat_setWidth, toNat_and3, Bool.and_eq_true, decide_eq_true_eq,
    bne_iff_ne, ne_eq]
  refine ⟨by omega, by omega⟩

theorem extract_zext (h16 : BitVec 16) : (h16.zeroExtend 32).extractLsb 15 0 = h16 := by
  apply BitVec.eq_of_toNat_eq
  have hlt := h16.isLt
  simp [BitVec.extractLsb_toNat, BitVec.toNat_setWidth]
  omega

/-- A 32-bit word with low bits 0b11 is no parcel for the fold. -/
theorem rvc_base {w : BitVec 32} (hw : w.extractLsb 1 0 = 0b11#2) :
    (w.toNat < 0x10000 && w.toNat &&& 3 != 3) = false := by
  have hl := low2_toNat w
  rw [hw] at hl
  simp only [toNat_and3, Bool.and_eq_false_iff, decide_eq_false_iff_not, bne_eq_false_iff_eq]
  right
  have : (0b11#2 : BitVec 2).toNat = 3 := rfl
  omega

/-- The bytes an instruction writes, on two machines with the same registers and translation state. -/
theorem footOf_congr {m m' : Arch_Model.Machine} (h : SameX m m') (hx : m'.x = m.x) (i : Arch_Model.Instr) :
    footOf m' i = footOf m i := by
  have hrx : Arch_Model.rX_bits m' = Arch_Model.rX_bits m := by funext r; simp only [Arch_Model.rX_bits, hx]
  have hmo : LIFTRV64Sail.Run.memOf m' i = LIFTRV64Sail.Run.memOf m i := by
    cases i <;> simp only [LIFTRV64Sail.Run.memOf, hrx]
  have hxl : Arch_Model.xlatPA m' = Arch_Model.xlatPA m := by funext v ac; exact xlatPA_congrX h v ac
  unfold footOf
  rw [hmo, hxl]

/-- **The bytes the runner's page-table fold writes** after the step from `m` with result `st` (`Run.fold`): a retired
instruction's (`footOf`), on the machine after the fetch, the instruction decoded from the step's word as the fold
decodes it. -/
def foldFoot (m : Arch_Model.Machine) (st : Arch_Model.Step) : Option (Nat × Nat) :=
  match st with
  | .Step_Execute .Retire_Success w =>
    let rvc := w.toNat < 0x10000 && w.toNat &&& 3 != 3
    let i := if rvc then Arch_Model.ext_decode_compressed (w.extractLsb 15 0) else Arch_Model.ext_decode m w
    footOf (Arch_Model.fetch m).2 i
  | _ => none

/-- The byte `k` is one the fold writes (`foldFoot`). -/
def foldIn (m : Arch_Model.Machine) (st : Arch_Model.Step) (k : Nat) : Prop :=
  match foldFoot m st with
  | some (pa, wd) => pa ≤ k ∧ k < pa + wd
  | none => False

theorem fold_inner (pages : Std.HashMap Nat ByteArray) (mf m' : Arch_Model.Machine) (i : Arch_Model.Instr) :
    (match LIFTRV64Sail.Run.memOf mf i with
      | some (va, some (_, wd)) =>
        let pa := match Arch_Model.xlatPA mf (BitVec.ofNat 64 va) (LIFTRV64Sail.Run.accOf i) with
          | .Ok pa => pa.toNat | .Err _ => va
        let t := LIFTRV64Sail.Run.setPages pages m'.mem pa wd
        (t, { m' with mem := LIFTRV64Sail.Run.memOfPages t })
      | some (va, none) =>
        match i with
        | .AMO _ _ _ _ _ wd _ =>
          let pa := match Arch_Model.xlatPA mf (BitVec.ofNat 64 va) .ReadWrite with
            | .Ok pa => pa.toNat | .Err _ => va
          let t := LIFTRV64Sail.Run.setPages pages m'.mem pa wd
          (t, { m' with mem := LIFTRV64Sail.Run.memOfPages t })
        | _ => (pages, m')
      | none => (pages, m')) =
    match footOf mf i with
      | some (pa, wd) => (LIFTRV64Sail.Run.setPages pages m'.mem pa wd,
          { m' with mem := LIFTRV64Sail.Run.memOfPages (LIFTRV64Sail.Run.setPages pages m'.mem pa wd) })
      | none => (pages, m') := by
  unfold footOf
  rcases LIFTRV64Sail.Run.memOf mf i with _ | ⟨va, _ | ⟨v, wd⟩⟩
  · rfl
  · cases i <;> rfl
  · rfl

/-- `Run.fold` writes `foldFoot`'s bytes of the step's memory into the page table, and gives the machine the table's
memory; it changes nothing else. -/
theorem fold_eq (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (st : Arch_Model.Step)
    (m' : Arch_Model.Machine) :
    LIFTRV64Sail.Run.fold pages m st m' = match foldFoot m st with
      | some (pa, wd) => (LIFTRV64Sail.Run.setPages pages m'.mem pa wd,
          { m' with mem := LIFTRV64Sail.Run.memOfPages (LIFTRV64Sail.Run.setPages pages m'.mem pa wd) })
      | none => (pages, m') := by
  obtain ⟨t, ht⟩ := fetch_frame m
  have hmo : ∀ i, LIFTRV64Sail.Run.memOf (Arch_Model.fetch m).2 i = LIFTRV64Sail.Run.memOf m i := by
    intro i; rw [ht]; rfl
  cases st with
  | Step_Pending_Interrupt _ _ => rfl
  | Step_Fetch_Failure _ _ => rfl
  | Step_Execute r w =>
    cases r with
    | Retire_Success =>
      simp only [LIFTRV64Sail.Run.fold, foldFoot]
      rw [← hmo]
      exact fold_inner pages (Arch_Model.fetch m).2 m' _
    | _ => rfl

theorem try_step_parts (m : Arch_Model.Machine) :
    (Arch_Model.try_step m).1 =
        (Arch_Model.run_hart_active { m with minstret_increment := Arch_Model.should_inc_minstret m m.priv }).1 ∧
      (Arch_Model.try_step m).2.mem =
        (Arch_Model.run_hart_active { m with minstret_increment := Arch_Model.should_inc_minstret m m.priv }).2.mem := by
  unfold Arch_Model.try_step
  dsimp only
  generalize Arch_Model.run_hart_active { m with minstret_increment := Arch_Model.should_inc_minstret m m.priv } = R
  obtain ⟨st, m2⟩ := R
  dsimp only
  refine ⟨rfl, ?_⟩
  cases st with
  | Step_Pending_Interrupt i p =>
    dsimp only; split <;> simp [Arch_Model.tick_pc, Arch_Model.Machine.setCsr, handle_interrupt_mem]
  | Step_Fetch_Failure v e =>
    dsimp only; split <;> simp [Arch_Model.tick_pc, Arch_Model.Machine.setCsr, handle_exception_mem]
  | Step_Execute r w =>
    cases r <;> dsimp only <;> split <;>
      simp [Arch_Model.tick_pc, Arch_Model.Machine.setCsr, Arch_Model.set_next_pc, handle_exception_mem,
        exception_handler_mem]

/-- **A step of the class changes memory only at the bytes the page-table fold writes** (`foldIn`: a retired store's,
SC's or AMO's, at its physical address on the machine after the fetch, as `Run.fold` computes it). -/
theorem try_step_frame (hdc : DecCov) {m : Arch_Model.Machine} (hpc : m.pc.getLsbD 0 = false)
    (hc : StepOK64 { m with minstret_increment := Arch_Model.should_inc_minstret m m.priv }) :
    ∀ k, ¬ foldIn m (Arch_Model.try_step m).1 k → (Arch_Model.try_step m).2.mem k = m.mem k := by
  intro k hk
  obtain ⟨h1, h2⟩ := try_step_parts m
  rw [h1] at hk
  rw [h2]
  generalize Arch_Model.should_inc_minstret m m.priv = b at hc hk ⊢
  have hdi : Arch_Model.dispatchInterrupt { m with minstret_increment := b } m.priv =
      Arch_Model.dispatchInterrupt m m.priv := rfl
  have hF := fetch_inc m b
  obtain ⟨t, ht⟩ := fetch_frame m
  have hmem := hc.mem
  have hxF : SameX (Arch_Model.fetch m).2 { (Arch_Model.fetch m).2 with minstret_increment := b } :=
    ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩
  cases hd : Arch_Model.dispatchInterrupt m m.priv with
  | some q =>
    obtain ⟨i, p⟩ := q
    have ha : Arch_Model.run_hart_active { m with minstret_increment := b } =
        (.Step_Pending_Interrupt i p, { m with minstret_increment := b }) := by
      simp only [Arch_Model.run_hart_active, hdi, hd]
    rw [ha]
  | none =>
    cases hfa : (Arch_Model.fetch m).1 with
    | F_Error e addr =>
      have ha : Arch_Model.run_hart_active { m with minstret_increment := b } =
          (.Step_Fetch_Failure addr e, { (Arch_Model.fetch m).2 with minstret_increment := b }) := by
        simp only [Arch_Model.run_hart_active, hdi, hd, hF, hfa]
      rw [ha]
      show (Arch_Model.fetch m).2.mem k = m.mem k
      rw [ht]
    | F_RVC h16 =>
      cases hz : Arch_Model.currentlyEnabled { (Arch_Model.fetch m).2 with minstret_increment := b } .Ext_Zca
      · have ha : Arch_Model.run_hart_active { m with minstret_increment := b } =
            (.Step_Execute .Illegal_Instruction (h16.zeroExtend 32),
              { (Arch_Model.fetch m).2 with minstret_increment := b }) := by
          simp only [Arch_Model.run_hart_active, hdi, hd, hF, hfa, hz, Bool.false_eq_true, ite_false]
        rw [ha]
        show (Arch_Model.fetch m).2.mem k = m.mem k
        rw [ht]
      · have hi : instrOf { m with minstret_increment := b } = some (Arch_Model.ext_decode_compressed h16) := by
          simp only [instrOf, hdi, hd, hF, hfa, hz, ite_true]
        have hm0 := hmem _ hi
        rw [hF] at hm0
        have hm := hm0.npc ((Arch_Model.fetch m).2.pc + 2#64)
        have hcov := hdc.cmp h16
        have hpcf : ({ (Arch_Model.fetch m).2 with minstret_increment := b } : Arch_Model.Machine).pc.getLsbD 0 = false := by
          show (Arch_Model.fetch m).2.pc.getLsbD 0 = false
          rw [ht]; exact hpc
        have hside := side_of_mem hm hpcf hcov.2
        have ha : Arch_Model.run_hart_active { m with minstret_increment := b } =
            (.Step_Execute (Arch_Model.execute (Arch_Model.set_next_pc
                { (Arch_Model.fetch m).2 with minstret_increment := b } ((Arch_Model.fetch m).2.pc + 2#64))
                (Arch_Model.ext_decode_compressed h16)).1 (h16.zeroExtend 32),
              (Arch_Model.execute (Arch_Model.set_next_pc
                { (Arch_Model.fetch m).2 with minstret_increment := b } ((Arch_Model.fetch m).2.pc + 2#64))
                (Arch_Model.ext_decode_compressed h16)).2) := by
          simp only [Arch_Model.run_hart_active, hdi, hd, hF, hfa, hz, ite_true]
        rw [ha] at hk ⊢
        dsimp only at hk ⊢
        have hmx : (Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
            ((Arch_Model.fetch m).2.pc + 2#64)).mem = m.mem := by
          show (Arch_Model.fetch m).2.mem = m.mem
          rw [ht]
        by_cases hr : (Arch_Model.execute (Arch_Model.set_next_pc
            { (Arch_Model.fetch m).2 with minstret_increment := b } ((Arch_Model.fetch m).2.pc + 2#64))
            (Arch_Model.ext_decode_compressed h16)).1 = .Retire_Success
        · rw [hr] at hk
          have hfoot : foldFoot m (.Step_Execute .Retire_Success (h16.zeroExtend 32)) =
              footOf (Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
                ((Arch_Model.fetch m).2.pc + 2#64)) (Arch_Model.ext_decode_compressed h16) := by
            simp only [foldFoot, rvc_zext h16 (fetch_rvc hfa), ite_true, extract_zext]
            exact footOf_congr (m := Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
              ((Arch_Model.fetch m).2.pc + 2#64)) (m' := (Arch_Model.fetch m).2) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩ rfl _
          have hk' : ¬ inFoot (Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
              ((Arch_Model.fetch m).2.pc + 2#64)) (Arch_Model.ext_decode_compressed h16) k := by
            unfold inFoot; rw [← hfoot]; exact hk
          rw [execute_frame hside k hk', hmx]
        · rw [execute_nonret hr, hmx]
    | F_Base w =>
      have hlow : w.extractLsb 1 0 = 0b11#2 := fetch_base_low (a := m) hfa
      have hdec : Arch_Model.ext_decode { (Arch_Model.fetch m).2 with minstret_increment := b } w =
          Arch_Model.ext_decode m w := by
        rw [ht]; rfl
      have hi : instrOf { m with minstret_increment := b } = some (Arch_Model.ext_decode m w) := by
        simp only [instrOf, hdi, hd, hF, hfa, hdec]
      have hm0 := hmem _ hi
      rw [hF] at hm0
      have hm := hm0.npc ((Arch_Model.fetch m).2.pc + 4#64)
      have hcov := hdc.base m w hlow
      have hpcf : ({ (Arch_Model.fetch m).2 with minstret_increment := b } : Arch_Model.Machine).pc.getLsbD 0 = false := by
        show (Arch_Model.fetch m).2.pc.getLsbD 0 = false
        rw [ht]; exact hpc
      have hside := side_of_mem hm hpcf hcov.2
      have ha : Arch_Model.run_hart_active { m with minstret_increment := b } =
          (.Step_Execute (Arch_Model.execute (Arch_Model.set_next_pc
              { (Arch_Model.fetch m).2 with minstret_increment := b } ((Arch_Model.fetch m).2.pc + 4#64))
              (Arch_Model.ext_decode m w)).1 w,
            (Arch_Model.execute (Arch_Model.set_next_pc
              { (Arch_Model.fetch m).2 with minstret_increment := b } ((Arch_Model.fetch m).2.pc + 4#64))
              (Arch_Model.ext_decode m w)).2) := by
        simp only [Arch_Model.run_hart_active, hdi, hd, hF, hfa, hdec]
      rw [ha] at hk ⊢
      dsimp only at hk ⊢
      have hmx : (Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
          ((Arch_Model.fetch m).2.pc + 4#64)).mem = m.mem := by
        show (Arch_Model.fetch m).2.mem = m.mem
        rw [ht]
      by_cases hr : (Arch_Model.execute (Arch_Model.set_next_pc
          { (Arch_Model.fetch m).2 with minstret_increment := b } ((Arch_Model.fetch m).2.pc + 4#64))
          (Arch_Model.ext_decode m w)).1 = .Retire_Success
      · rw [hr] at hk
        have hfoot : foldFoot m (.Step_Execute .Retire_Success w) =
            footOf (Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
              ((Arch_Model.fetch m).2.pc + 4#64)) (Arch_Model.ext_decode m w) := by
          simp only [foldFoot, rvc_base hlow, Bool.false_eq_true, ite_false]
          exact footOf_congr (m := Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
            ((Arch_Model.fetch m).2.pc + 4#64)) (m' := (Arch_Model.fetch m).2) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩ rfl _
        have hk' : ¬ inFoot (Arch_Model.set_next_pc { (Arch_Model.fetch m).2 with minstret_increment := b }
            ((Arch_Model.fetch m).2.pc + 4#64)) (Arch_Model.ext_decode m w) k := by
          unfold inFoot; rw [← hfoot]; exact hk
        rw [execute_frame hside k hk', hmx]
      · rw [execute_nonret hr, hmx]



/-! ## The fold keeps the memory -/

theorem driverStep_fst (m : Arch_Model.Machine) (cnt : Nat) :
    (Arch_Model.driverStep m cnt).1 = (Arch_Model.try_step m).1 := by
  unfold Arch_Model.driverStep
  dsimp only
  split <;> rfl

theorem driverStep_mem (m : Arch_Model.Machine) (cnt : Nat) :
    (Arch_Model.driverStep m cnt).2.1.mem = (Arch_Model.try_step m).2.mem := by
  unfold Arch_Model.driverStep
  dsimp only
  split
  · exact tick_clock_mem _
  · rfl

/-- **The runner's page-table fold keeps the memory, for every step of the class**: from a table whose pages hold 4096
bytes and whose memory is the machine's, after a driver step of the class the fold gives the machine the step's
memory, and the table after the fold has 4096-byte pages and is the folded machine's memory. -/
theorem fold_step (hdc : DecCov) {pages : Std.HashMap Nat ByteArray} {m : Arch_Model.Machine} (cnt : Nat)
    (hp : LIFTRV64Sail.Run.PagesOK pages) (hi : LIFTRV64Sail.Run.memOfPages pages = m.mem)
    (hpc : m.pc.getLsbD 0 = false)
    (hc : StepOK64 { m with minstret_increment := Arch_Model.should_inc_minstret m m.priv }) :
    (∀ k, (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).2.mem k =
        (Arch_Model.driverStep m cnt).2.1.mem k) ∧
      LIFTRV64Sail.Run.PagesOK
        (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).1 ∧
      LIFTRV64Sail.Run.memOfPages
          (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).1 =
        (LIFTRV64Sail.Run.fold pages m (Arch_Model.driverStep m cnt).1 (Arch_Model.driverStep m cnt).2.1).2.mem := by
  have hfr := try_step_frame hdc hpc hc
  have hst := driverStep_fst m cnt
  have hdm := driverStep_mem m cnt
  rw [fold_eq]
  generalize hD : Arch_Model.driverStep m cnt = D at hst hdm
  obtain ⟨st, m', cnt'⟩ := D
  simp only at hst hdm ⊢
  subst hst
  cases hF : foldFoot m (Arch_Model.try_step m).1 with
  | none =>
    refine ⟨fun k => rfl, hp, ?_⟩
    funext k
    rw [hi, hdm, hfr k (by simp only [foldIn, hF]; exact id)]
  | some q =>
    obtain ⟨pa, wd⟩ := q
    obtain ⟨hp', hs⟩ := LIFTRV64Sail.Run.setPages_spec hp m'.mem pa wd
    refine ⟨fun k => ?_, hp', rfl⟩
    show LIFTRV64Sail.Run.memOfPages (LIFTRV64Sail.Run.setPages pages m'.mem pa wd) k = m'.mem k
    rw [hs k]
    split
    · rfl
    · next hk =>
      rw [hi, hdm, hfr k (by simp only [foldIn, hF]; exact hk)]

end LIFTRV64Sail.Sail_Bridge
