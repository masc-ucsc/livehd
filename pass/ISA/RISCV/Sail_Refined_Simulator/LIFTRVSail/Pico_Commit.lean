/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the `pico` profile at commit level (milestone M3c, instance B)

TEMPORARY: to be replaced by the user's spec. `accOf`, `retOf` and `sem` (the commit record of an
instruction: its access and its retirement) are written by hand from the profile's definitions; they are
not generated from `Arch_Model` or Sail. What ties them to `Arch_Model`: the profile is `Arch_Model` on the
pico platform (R1-L6), and the records' pc, word and trap are `Arch_Model`'s (`commits_arch`).

`LIFT.Commit` (`LIFT/Commit.lean`) is the commit-level spec of a profile: one commit record per
instruction, the instruction word and the load data as inputs. This module is its instance for the
`pico` profile (`Pico_Profile.lean`: PicoRV32's RV32I, traps halt), from the profile's own
definitions (`decode`, `effect`, `loadVal`, `strobes`, `lanes`, `misTarget`), which R1-L6 proves
equal to `Arch_Model` on the pico platform (`Pico_Arch_Proof.lean`, `Pico.step_eq`).

- `ArchSt`: the architectural state at commit level, the pc and x1..x31.
- `accOf`, `retOf`: an instruction's access and retirement, from its `Effect`. The access is an
  aligned word access (`LIFT.Commit.Acc`), as PicoRV32's bus and its RVFI port show it: the word
  address; a load reads the whole word (read mask 1111) and takes the lane it needs; a store writes
  its strobed bytes, in their lanes (`lanes`). A trap retires nothing: no register, no access, the
  next pc 0, and the spec halts (`halted`: everything 0).
- `sem : LIFT.Commit.Sem ArchSt 32 4`, the profile's commit-level semantics; `spec` is
  `LIFT.Commit.spec sem`.
- `view`: `Pico.ref`'s run at commit level: a running state stands for the fetch of its next
  instruction (its pc, its registers), and its step retires that instruction with the word it holds
  (`s.w`, fetched by the previous step, `tw` applied) and the word its load reads; the reset fetch
  retires nothing; a halted state is the spec's halted state.
- **`refines`** (`hP` before the certificate): the `pico` reference's run from any image refines
  `spec`, from `View.refines` with one lemma per instruction kind (`step_ok`).
- `commits img n`: the profile's commit records of `n` steps from an image (the commit-level analog
  of `trace img n`); **`stream_eq`**: the run's stream as a run of `spec` is their events.
- `memIf`, `env img`: the memory hypothesis. Each fetch reads the image after the stores of all
  instructions but the previous one (PicoRV32 fetches the next word before an instruction's data
  access: `Pico_Profile.lean`, rule 5), each load the image after all earlier stores (`envMem`).
  **`obeys`**: the reference's run obeys it (`hEP`).
- The cross-check with the bus level (M3b): **`commits_cross`**: the commit records' (pc, word, trap)
  are the retirement entries (`Tx.commit`) of the bus-level record `trace img n`, in order.

Mathlib-free, kernel-only.
-/
import LIFT.Commit
import LIFTRVSail.Pico_Profile

namespace LIFTRVSail.PicoCommit

open LIFT LIFT.Commit LIFTRVSail.Pico

/-! ## The `pico` profile's commit-level semantics -/

/-- The architectural state at commit level: the pc of the next instruction and x1..x31. -/
structure ArchSt where
  pc : BitVec 32
  x  : Regs

/-- A trap's retirement: no register, no next pc (the spec halts). -/
def trapRet : Ret 32 := ⟨0, 0, true, 0⟩

/-- The value reported for a write of `v` to `rd`: 0 when rd is x0. -/
def wv (rd : BitVec 5) (v : BitVec 32) : BitVec 32 := if rd = 0 then 0 else v

/-- An instruction's access, from its effect: a load reads its word, a store writes its strobed
bytes; a misaligned access is never made (it traps). -/
def accOf : Effect → Acc 32 4
  | .load wd _ _ a => if misaligned wd a then Acc.none else ⟨wordAddr a, 0b1111#4, 0, 0⟩
  | .store wd a v => if misaligned wd a then Acc.none else ⟨wordAddr a, 0, strobes wd a, lanes wd a v⟩
  | _ => Acc.none

/-- An instruction's retirement at `pc`, from its effect and the word its load read (`d`). -/
def retOf (pc : BitVec 32) (e : Effect) (d : BitVec 32) : Ret 32 :=
  match e with
  | .next rd v => ⟨rd, wv rd v, false, pc + 4⟩
  | .jump rd v t => if misTarget t then trapRet else ⟨rd, wv rd v, false, t⟩
  | .branch taken t =>
    if taken && misTarget t then trapRet else ⟨0, 0, false, if taken then t else pc + 4⟩
  | .load wd u rd a =>
    if misaligned wd a then trapRet else ⟨rd, wv rd (loadVal wd u a d), false, pc + 4⟩
  | .store wd a _ => if misaligned wd a then trapRet else ⟨0, 0, false, pc + 4⟩
  | .illegal => trapRet

/-- **The `pico` profile at commit level.** -/
def sem : Sem ArchSt 32 32 4 where
  pc a := a.pc
  acc a w := accOf (effect (decode w) a.pc a.x)
  ret a w d := retOf a.pc (effect (decode w) a.pc a.x) d
  next a w d :=
    let r := retOf a.pc (effect (decode w) a.pc a.x) d
    ⟨r.pcNext, setX a.x r.rd r.value⟩
  halted := ⟨0, Vector.replicate 31 0⟩

/-- The `pico` profile's commit spec. -/
abbrev spec := LIFT.Commit.spec sem

/-! ## The reference's run at commit level -/

/-- The word the load of the instruction `s.w` reads: the memory's word at its word address (the
prefetch before it writes nothing); 0 for any other instruction. -/
def loadData (s : State) : BitVec 32 :=
  match effect (decode s.w) s.pc s.x with
  | .load wd _ _ a => if misaligned wd a then 0 else rd32 s.mem (wordAddr a)
  | _ => 0

/-- **`Pico.ref`'s run at commit level.** -/
def view : View State ArchSt 32 32 where
  st s := match s.status with
    | .reset => ⟨.fetch, ⟨pico.resetPc, s.x⟩, 0, 0⟩
    | .run => ⟨.fetch, ⟨s.pc, s.x⟩, 0, 0⟩
    | .halt => ⟨.halt, sem.halted, 0, 0⟩
  ins s := match s.status with
    | .run => some (s.w, loadData s)
    | _ => none

theorem setX_wv (x : Regs) (rd : BitVec 5) (v : BitVec 32) : setX x rd (wv rd v) = setX x rd v := by
  unfold wv
  by_cases h : rd = 0
  · subst h; simp [setX]
  · rw [if_neg h]

theorem setX_zero (x : Regs) (v : BitVec 32) : setX x 0#5 v = x := by
  simp [setX]

/-- One instruction step of the reference is `sem`'s: its next commit state is `sem.after`. -/
theorem exec_after (s : State) (hrun : s.status = .run) :
    view.st (exec s).1 = sem.after ⟨s.pc, s.x⟩ s.w (loadData s) := by
  obtain ⟨e, he⟩ : ∃ e, effect (decode s.w) s.pc s.x = e := ⟨_, rfl⟩
  cases e with
  | next rd v => simp [exec, Sem.after, sem, loadData, he, view, issue, retOf, setX_wv, hrun]
  | jump rd v t =>
    by_cases h : misTarget t <;>
      simp [exec, Sem.after, sem, loadData, he, view, issue, retOf, h, trapRet, setX_wv, hrun]
  | branch taken t =>
    cases taken <;> by_cases h : misTarget t <;>
      simp [exec, Sem.after, sem, loadData, he, view, issue, retOf, h, trapRet, setX_zero, hrun]
  | load wd u rd a =>
    by_cases h : misaligned wd a <;>
      simp [exec, Sem.after, sem, loadData, he, view, issue, retOf, h, trapRet, setX_wv, applyReq, fetch, hrun]
  | store wd a v =>
    by_cases h : misaligned wd a <;>
      simp [exec, Sem.after, sem, loadData, he, view, issue, retOf, h, trapRet, setX_zero, hrun]
  | illegal => simp [exec, Sem.after, sem, loadData, he, view, issue, retOf, trapRet]

/-- An instruction step never goes back to reset. -/
theorem exec_status (s : State) (hrun : s.status = .run) : (exec s).1.status ≠ .reset := by
  obtain ⟨e, he⟩ : ∃ e, effect (decode s.w) s.pc s.x = e := ⟨_, rfl⟩
  cases e with
  | next => simp [exec, he, issue, hrun]
  | jump rd v t => by_cases h : misTarget t <;> simp [exec, he, issue, h, hrun]
  | branch taken t => cases taken <;> by_cases h : misTarget t <;> simp [exec, he, issue, h, hrun]
  | load wd u rd a => by_cases h : misaligned wd a <;> simp [exec, he, issue, h, hrun]
  | store wd a v => by_cases h : misaligned wd a <;> simp [exec, he, issue, h, hrun]
  | illegal => simp [exec, he, issue]

/-- **The obligation of every step** (`View.StepOK`): the reset fetch keeps the commit state; an
instruction starts at a fetch and ends in `sem.after`. -/
theorem step_ok (s : State) (hd : ref.done s = false) (s' : State) (hs : ref.step s = some s') :
    view.StepOK sem s s' := by
  have hs' : s' = (next s).1 := (Option.some.inj hs).symm
  subst hs'
  unfold View.StepOK
  cases hst : s.status with
  | reset => simp [view, hst, next, issue]
  | run =>
    have hins : view.ins s = some (s.w, loadData s) := by simp [view, hst]
    rw [hins]
    have hst0 : view.st s = ⟨.fetch, ⟨s.pc, s.x⟩, 0, 0⟩ := by simp [view, hst]
    rw [hst0]
    refine ⟨rfl, ?_⟩
    have : (next s).1 = (exec s).1 := by simp [next, hst]
    rw [this]
    exact exec_after s hst
  | halt => simp [ref, hst] at hd

/-- **The `pico` reference's run refines the profile's commit spec** (`hP` of `fast_rtl_streams`,
before the certificate), from every state. -/
theorem refines (r : State) : (ref.exec view.map r).Refines spec :=
  View.refines sem (by decide) ref view (fun _ => True) (fun s _ hd s' hs => ⟨trivial, step_ok s hd s' hs⟩)
    trivial

/-- **The profile's commit records** of `n` steps from an image: one per instruction retired,
none for the reset fetch. -/
def commits (img : HDLProof.Run.Image) (n : Nat) : List (Rec 32 32 4) :=
  ref.trace (view.recs sem) (ref.start img none) n

/-- **The run's stream is the profile's commit records**: as a run of `spec`, the reference's run
from an image shows the events of `commits img n` after `n` steps. -/
theorem stream_eq (img : HDLProof.Run.Image) (n : Nat) :
    (ref.exec view.map (ref.start img none)).stream spec () n
      = ((commits img n).map Rec.events).flatten.map (·.2) :=
  View.stream sem (by decide) ref view (fun _ => True) (fun s _ hd s' hs => ⟨trivial, step_ok s hd s' hs⟩)
    trivial n

/-! ## The memory hypothesis -/

/-- PicoRV32's memory at commit level: a fetch reads the word at the pc's word address (`tw`, the
word PicoRV32 keeps), a load the word at its address, a store writes its strobed bytes; a fetch
reads the memory before the previous instruction's store (`prefetch`). -/
def memIf : MemIf LIFT.Mem 32 4 where
  fetch m pc := tw (rd32 m (wordAddr pc))
  load m a := rd32 m a.addr
  store m a := if a.wmask = 0 then m else wr32 m a.addr a.wmask a.wdata
  prefetch := true

/-- **The program image's memory as the commit level's environment.** -/
def env (img : HDLProof.Run.Image) : HDLProof.Theory.Env Unit (Obs 32 4) (BitVec 32) :=
  envMem memIf (imageByte img)


/-- The memories a reference state stands for: the memory its next instruction's word was read
from (before the previous instruction's store), and the memory now. -/
def MemJ (s : State) (p : LIFT.Mem × LIFT.Mem) : Prop :=
  (s.status = .reset → s.mem = p.2 ∧ p.1 = p.2) ∧
  (s.status = .run → s.mem = p.2 ∧ s.w = tw (rd32 p.1 (wordAddr s.pc)))

/-- One instruction's memory: after it, the memory is its store's, and the next word (if it runs
on) was read from the memory before that store. -/
theorem exec_memJ (s : State) :
    (exec s).1.mem = memIf.store s.mem (accOf (effect (decode s.w) s.pc s.x)) ∧
    ((exec s).1.status = .run → (exec s).1.w = tw (rd32 s.mem (wordAddr (exec s).1.pc))) := by
  simp only [exec]
  generalize effect (decode s.w) s.pc s.x = e
  cases e with
  | next rd v => simp [issue, applyReq, fetch, memIf, accOf, Acc.none]
  | jump rd v t =>
    by_cases h : misTarget t <;> simp [issue, applyReq, fetch, memIf, accOf, Acc.none, h]
  | branch taken t =>
    cases taken <;> by_cases h : misTarget t <;> simp [issue, applyReq, fetch, memIf, accOf, Acc.none, h]
  | load wd u rd a =>
    by_cases h : misaligned wd a <;> simp [issue, applyReq, fetch, memIf, accOf, Acc.none, h]
  | store wd a v =>
    by_cases h : misaligned wd a <;> simp [issue, applyReq, fetch, memIf, accOf, Acc.none, h]
  | illegal => simp [issue, applyReq, fetch, memIf, accOf, Acc.none]

/-- The load data the view takes is the memory's answer to the instruction's access. -/
theorem loadData_eq (s : State) :
    loadData s = (if (accOf (effect (decode s.w) s.pc s.x)).rmask = 0 then 0
      else memIf.load s.mem (accOf (effect (decode s.w) s.pc s.x))) := by
  simp only [loadData]
  generalize effect (decode s.w) s.pc s.x = e
  cases e with
  | load wd u rd a => by_cases h : misaligned wd a <;> simp [accOf, h, memIf, Acc.none]
  | store wd a v => by_cases h : misaligned wd a <;> simp [accOf, h, Acc.none]
  | _ => simp [accOf, Acc.none]

/-- **The profile's commit records are answered by the image's memory**: each word is the
memory's answer to its fetch, each load's data the answer to its access. -/
theorem recsOK (img : HDLProof.Run.Image) (n : Nat) :
    memIf.RecsOK (imageByte img, imageByte img) (commits img n) := by
  have h := IsaRef.trace_induct ref (view.recs sem)
    (fun s l => memIf.RecsOK (imageByte img, imageByte img) l
      ∧ MemJ s (memIf.afterRecs (imageByte img, imageByte img) l))
    (r0 := ref.start img none) ⟨trivial, fun _ => ⟨rfl, rfl⟩, fun h => by simp only [ref, start] at h; cases h⟩
    (fun s l ⟨hok, hj⟩ hd s' hst => by
      have hs' : s' = (next s).1 := (Option.some.inj hst).symm
      subst hs'
      generalize hp : memIf.afterRecs (imageByte img, imageByte img) l = p at hj
      obtain ⟨mp, mc⟩ := p
      cases hstat : s.status with
      | reset =>
        obtain ⟨hm, h12⟩ := hj.1 hstat
        simp only at hm h12
        have hr : view.recs sem s = [] := by simp [View.recs, view, hstat]
        rw [hr, List.append_nil]
        refine ⟨hok, ?_⟩
        rw [hp]
        refine ⟨fun h => by simp [next, hstat] at h, fun _ => ?_⟩
        simp [next, hstat, issue, applyReq, fetch, hm, h12, pico]
      | run =>
        obtain ⟨hm, hw⟩ := hj.2 hstat
        simp only at hm hw
        have hr : view.recs sem s = [sem.record ⟨s.pc, s.x⟩ s.w (loadData s)] := by
          simp [View.recs, view, hstat]
        rw [hr]
        have hn : (next s).1 = (exec s).1 := by simp [next, hstat]
        obtain ⟨hem, hew⟩ := exec_memJ s
        refine ⟨(memIf.recsOK_append _ _ _).mpr ⟨hok, ?_⟩, ?_⟩
        · rw [hp]
          refine ⟨?_, ?_, trivial⟩
          · simp only [Sem.record, memIf, ite_true, BitVec.setWidth_eq, sem]; exact hw
          · simp only [Sem.record, sem]; rw [loadData_eq, hm]; rfl
        · rw [MemIf.afterRecs_append, hp]
          simp only [MemIf.afterRecs, Sem.record, sem]
          rw [hn]
          refine ⟨fun h => ?_, fun h => ⟨?_, ?_⟩⟩
          · exfalso
            exact exec_status s hstat h
          · rw [hem, hm]
          · rw [hew h, hm]
      | halt => simp [ref, hstat] at hd) n
  exact h.1

/-- **The `pico` reference's run obeys the image's memory** (`hEP` of `fast_rtl_streams`, before
the certificate). -/
theorem obeys (img : HDLProof.Run.Image) :
    (ref.exec view.map (ref.start img none)).Obeys spec (env img) := by
  intro n
  rw [HDLProof.Theory.Spec.obeys_iff_annot,
    View.annot sem (by decide) ref view (fun _ => True) (fun s _ hd s' hs => ⟨trivial, step_ok s hd s' hs⟩)
      trivial n]
  exact MemIf.obeysA_recs memIf (imageByte img) _ [] (recsOK img n)

/-! ## The cross-check with the bus level (M3b) -/

/-- A bus-level record's retirement entry (`Tx.commit`): its pc, word and trap. -/
def commitOf : Tx → Option (BitVec 32 × BitVec 32 × Bool)
  | .commit pc w t => some (pc, w, t)
  | .bus _ _ => none

/-- A commit record's pc, word and trap. -/
def pit (c : Rec 32 32 4) : BitVec 32 × BitVec 32 × Bool := (c.pc, c.insn, c.ret.trap)

/-- Each step: its commit record's (pc, word, trap) is its bus-level record's one retirement entry. -/
theorem step_cross (s : State) : (view.recs sem s).map pit = (txs s).filterMap commitOf := by
  cases hst : s.status with
  | reset => simp [View.recs, view, hst, txs, next, issue, commitOf, List.filterMap_cons, List.filterMap_nil]
  | halt => simp [View.recs, view, hst, txs, next]
  | run =>
    have hr : view.recs sem s = [sem.record ⟨s.pc, s.x⟩ s.w (loadData s)] := by simp [View.recs, view, hst]
    have hx : txs s = (exec s).2 := by simp [txs, next, hst]
    rw [hr, hx]
    obtain ⟨e, he⟩ : ∃ e, effect (decode s.w) s.pc s.x = e := ⟨_, rfl⟩
    cases e with
    | next rd v => simp [exec, he, issue, commitOf, pit, Sem.record, sem, retOf, List.filterMap_cons, List.filterMap_nil]
    | jump rd v t =>
      by_cases h : misTarget t <;> simp [exec, he, issue, commitOf, pit, Sem.record, sem, retOf, List.filterMap_cons, List.filterMap_nil, h, trapRet]
    | branch taken t =>
      cases taken <;> by_cases h : misTarget t <;>
        simp [exec, he, issue, commitOf, pit, Sem.record, sem, retOf, List.filterMap_cons, List.filterMap_nil, h, trapRet]
    | load wd u rd a =>
      by_cases h : misaligned wd a <;> simp [exec, he, issue, commitOf, pit, Sem.record, sem, retOf, List.filterMap_cons, List.filterMap_nil, h, trapRet]
    | store wd a v =>
      by_cases h : misaligned wd a <;> simp [exec, he, issue, commitOf, pit, Sem.record, sem, retOf, List.filterMap_cons, List.filterMap_nil, h, trapRet]
    | illegal => simp [exec, he, issue, commitOf, pit, Sem.record, sem, retOf, List.filterMap_cons, List.filterMap_nil, trapRet]

theorem trace_cross (r : State) :
    ∀ n, (ref.trace (view.recs sem) r n).map pit = (ref.trace txs r n).filterMap commitOf
  | 0 => rfl
  | n + 1 => by
    simp only [IsaRef.trace, List.map_append, List.filterMap_append, trace_cross r n]
    split
    · rw [step_cross]
    · rfl

/-- **The commit level and the bus level retire the same instructions**: the commit records of `n`
steps from an image, each as its (pc, word, trap), are the retirement entries of the bus-level record
of the same `n` steps (`trace img n`, M3b's left side), in order. -/
theorem commits_cross (img : HDLProof.Run.Image) (n : Nat) :
    (commits img n).map pit = (trace img n).filterMap commitOf :=
  trace_cross _ n

end LIFTRVSail.PicoCommit
