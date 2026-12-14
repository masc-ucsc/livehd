/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# A toy instance of the commit level (milestone M3c's self-test)

Instance B of `LIFT.fast_rtl_streams` on a toy profile, end to end: the commit spec of a profile
(`LIFT.Commit.spec`), its certificate, a reference and its engine, and the theorem for every design
that passes its refinement-map check against the certificate through an RVFI-style port.

- The toy profile: a 2-bit machine, a pc and one register `acc`; an instruction is a 2-bit word:
  0 INC (`acc + 1`), 1 LD (`acc` := the word at address `acc`), 2 ST (the word at address `pc` := `acc`),
  3 HALT (a trap). `sem : Sem TA 2 2 1`. INC, LD and ST read `acc`, reported as register 1; every
  instruction runs in mode 3 with ixl 1 and none is a trap handler's first. The order counts in 2 bits
  (`ow` = 2).
- `toyRef`, `toyEngine`: the reference (the pc, `acc`, a memory of four 2-bit words, running or
  halted) and the engine (the reference, step by step); `toyEngine_sound`: the contract.
- `view`, `refines`, `obeys`: the counting reference's run (`view.cref toyRef 2`, the reference with the
  order) refines the commit spec and obeys the memory's environment (`View.refines`,
  `MemIf.obeysA_recs`).
- C_toy (`CommitToyCert.lean`, written by `commit_cert/toy_cp.py`): `CommitToyInterp.lean` evaluates the
  certificate in the kernel on every state and response; `CommitToyRTL.lean`: C_toy refines the commit
  spec (`refinesC`), and **`rtl_streams`**: for every design that passes the check against C_toy, the toy
  engine's stream and the design's agree.

`pass/lean/tools/tests/rtl_commit_toy_test.sh` checks a toy core with an RVFI-style port (`toyI`,
passes) and its mutant (`toyM`, fails) against C_toy, and applies `rtl_streams` to the verdicts.
Mathlib-free.
-/
import LIFT.Commit
import LIFT.RTLToy

namespace LIFT.CommitToy

open HDLProof HDLProof.Sym HDLProof.Kit HDLProof.Check Compiler Projection Projection.MemProjection
  Projection.Hw Projection.HwMem LIFT.Commit

/-! ## The toy profile -/

/-- The toy's architectural state: the pc and `acc`. -/
structure TA where
  pc  : BitVec 2
  acc : BitVec 2
  deriving DecidableEq

/-- The toy profile's retirement of word `w` from `a` with load data `d`. -/
def ret (a : TA) (w d : BitVec 2) : Ret 2 :=
  if w = 3#2 then ⟨0, 0, true, 0⟩
  else if w = 0#2 then ⟨1, a.acc + 1, false, a.pc + 1⟩
  else if w = 1#2 then ⟨1, d, false, a.pc + 1⟩
  else ⟨0, 0, false, a.pc + 1⟩

/-- The register the toy instruction `w` reads: `acc`, as register 1, for INC, LD and ST. -/
def src (a : TA) (w : BitVec 2) : Src 2 := if w = 3#2 then Src.none else ⟨1, a.acc, 0, 0⟩

/-- **The toy profile at commit level.** -/
def sem : Sem TA 2 2 1 where
  pc a := a.pc
  mode _ := 3
  ixl _ := 1
  intr _ := false
  src := src
  acc a w := if w = 1#2 then ⟨a.acc, 1, 0, 0⟩ else if w = 2#2 then ⟨a.pc, 0, 1, a.acc⟩ else Acc.none
  ret := ret
  next a w d := ⟨(ret a w d).pcNext, if (ret a w d).rd = 1#5 then (ret a w d).value else a.acc⟩
  halted := ⟨0, 0⟩

/-! ## The reference and its engine -/

/-- The toy reference's state. -/
structure TState where
  run : Bool
  pc  : BitVec 2
  acc : BitVec 2
  mem : BitVec 2 → BitVec 2

/-- The memory of an image: the low two bits of its byte at each of the four addresses. -/
def memOf (img : HDLProof.Run.Image) (k : BitVec 2) : BitVec 2 :=
  let say (acc : Option UInt8) (seg : HDLProof.Run.Segment) : Option UInt8 :=
    if seg.addr ≤ k.toNat ∧ k.toNat < seg.addr + seg.memsz then
      some (if h : k.toNat - seg.addr < seg.bytes.size then seg.bytes[k.toNat - seg.addr] else 0)
    else acc
  ((img.segments.foldl say none).getD 0).toBitVec.setWidth 2

/-- One instruction. -/
def exec (r : TState) : TState :=
  let w := r.mem r.pc
  if w = 3#2 then { r with run := false }
  else if w = 0#2 then { r with pc := r.pc + 1, acc := r.acc + 1 }
  else if w = 1#2 then { r with pc := r.pc + 1, acc := r.mem r.acc }
  else { r with pc := r.pc + 1, mem := fun k => if k = r.pc then r.acc else r.mem k }

/-- **The toy reference**: one instruction per step; it ends at HALT. -/
def toyRef : IsaRef TState where
  start img _ := ⟨true, 0, 0, memOf img⟩
  step r := some (exec r)
  done r := !r.run

/-- The toy engine: the reference, step by step. -/
def toyEngine : IsaEngine TState TState :=
  IsaEngine.ofStep "toy" (fun img _ => ⟨true, 0, 0, memOf img⟩) (fun r => some (exec r)) (fun r => !r.run) id
    (fun _ _ => none)

theorem toyEngine_sound : toyEngine.SoundWith toyRef (fun _ => True) :=
  IsaEngine.ofStep_sound _ _ _ _ _ _ toyRef _ (fun _ _ => rfl) (fun _ _ => ⟨fun _ _ => trivial, rfl⟩) (fun _ => rfl)

/-! ## The reference at commit level -/

/-- The word a step's load reads: the word at address `acc` for LD, else 0. -/
def loadOf (r : TState) : BitVec 2 := if r.mem r.pc = 1#2 then r.mem r.acc else 0

/-- **The toy reference's run at commit level.** -/
def view : View TState TA 2 2 where
  st r := if r.run then ⟨.fetch, ⟨r.pc, r.acc⟩, 0, 0⟩ else ⟨.halt, sem.halted, 0, 0⟩
  ins r := if r.run then some (r.mem r.pc, loadOf r) else none

theorem step_ok (r : TState) (hd : toyRef.done r = false) (r' : TState) (hs : toyRef.step r = some r') :
    view.StepOK sem r r' := by
  have hr : r.run = true := by simpa [toyRef] using hd
  have hs' : r' = exec r := (Option.some.inj hs).symm
  subst hs'
  unfold View.StepOK
  simp only [view, hr, ↓reduceIte, true_and]
  simp only [exec, Sem.after, sem, ret, loadOf]
  by_cases h3 : r.mem r.pc = 3#2
  · simp [h3]
  · by_cases h0 : r.mem r.pc = 0#2
    · simp [h0, hr]
    · by_cases h1 : r.mem r.pc = 1#2
      · simp [h1, hr]
      · simp [h3, h0, h1, hr]

/-- The toy reference with the order, counted in 2 bits. -/
abbrev cref : IsaRef (TState × BitVec 2) := view.cref toyRef 2

/-- **The toy reference's run, with the order, refines the toy profile's commit spec.** -/
theorem refines (r : TState) (k : BitVec 2) : (cref.exec (view.map 2) (r, k)).Refines (spec sem 2) :=
  View.refines sem (by decide) toyRef view (fun _ => True) (fun s _ hd s' hs => ⟨trivial, step_ok s hd s' hs⟩)
    trivial k

/-! ## The memory hypothesis -/

/-- The toy's memory: a fetch reads the word at the pc, a load at its address, a store writes. -/
def memIf : MemIf (BitVec 2 → BitVec 2) 2 1 where
  fetch m pc := m pc
  load m a := m a.addr
  store m a := if a.wmask = 0 then m else fun k => if k = a.addr then a.wdata else m k
  prefetch := false

/-- The memories a reference state stands for. -/
def MemJ (r : TState) (p : (BitVec 2 → BitVec 2) × (BitVec 2 → BitVec 2)) : Prop :=
  r.run = true → r.mem = p.2

theorem recsOK (img : HDLProof.Run.Image) (n : Nat) :
    memIf.RecsOK (memOf img, memOf img) (cref.trace (view.recs sem) (cref.start img none) n) := by
  have h := IsaRef.trace_induct cref (view.recs sem)
    (fun p l => memIf.RecsOK (memOf img, memOf img) l ∧ MemJ p.1 (memIf.afterRecs (memOf img, memOf img) l))
    (r0 := cref.start img none) ⟨trivial, fun _ => rfl⟩
    (fun p l ⟨hok, hj⟩ hd p' hst => by
      obtain ⟨r, k⟩ := p
      obtain ⟨hst1, -⟩ := view.cref_step toyRef hst
      have hr : r.run = true := by simpa [cref, View.cref, toyRef] using hd
      have hs' : p'.1 = exec r := (Option.some.inj hst1).symm
      generalize hp : memIf.afterRecs (memOf img, memOf img) l = q at hj
      obtain ⟨mp, mc⟩ := q
      have hm : r.mem = mc := hj hr
      have hrec : view.recs sem (r, k) = [sem.record ⟨r.pc, r.acc⟩ k (r.mem r.pc) (loadOf r)] := by
        simp [View.recs, view, hr]
      show memIf.RecsOK (memOf img, memOf img) (l ++ view.recs sem (r, k)) ∧
        MemJ p'.1 (memIf.afterRecs (memOf img, memOf img) (l ++ view.recs sem (r, k)))
      rw [hs']
      rw [hrec]
      refine ⟨(memIf.recsOK_append _ _ _).mpr ⟨hok, ?_⟩, ?_⟩
      · rw [hp]
        refine ⟨?_, ?_, trivial⟩
        · simp [Sem.record, Sem.fetchOf, memIf, hm, sem]
        · simp only [Sem.record, sem, loadOf, memIf, hm]
          by_cases h1 : mc r.pc = 1#2 <;> simp [h1]
          by_cases h2 : mc r.pc = 2#2 <;> simp [h2, Acc.none]
      · rw [MemIf.afterRecs_append, hp]
        intro hr'
        simp only [MemIf.afterRecs, Sem.record, sem, memIf, exec, hm] at hr' ⊢
        by_cases h3 : mc r.pc = 3#2
        · simp [h3] at hr'
        · by_cases h0 : mc r.pc = 0#2
          · simp [h0, Acc.none]
          · by_cases h1 : mc r.pc = 1#2
            · simp [h1]
            · have h2 : mc r.pc = 2#2 := by
                have := (mc r.pc).isLt
                apply BitVec.eq_of_toNat_eq
                have e0 : (mc r.pc).toNat ≠ 0 := fun e => h0 (BitVec.eq_of_toNat_eq e)
                have e1 : (mc r.pc).toNat ≠ 1 := fun e => h1 (BitVec.eq_of_toNat_eq e)
                have e3 : (mc r.pc).toNat ≠ 3 := fun e => h3 (BitVec.eq_of_toNat_eq e)
                simp; omega
              simp [h2]) n
  exact h.1

/-- The image's memory as the toy's environment. -/
def env (img : HDLProof.Run.Image) : Theory.Env Unit (Obs 2 1 2) (BitVec 2) := envMem memIf (memOf img)

/-- **The toy reference's run, with the order, obeys the image's memory.** -/
theorem obeys (img : HDLProof.Run.Image) :
    (cref.exec (view.map 2) (cref.start img none)).Obeys (spec sem 2) (env img) := by
  intro n
  rw [show cref.start img none = (toyRef.start img none, 0) from rfl, Theory.Spec.obeys_iff_annot,
    View.annot sem (by decide) toyRef view (fun _ => True) (fun s _ hd s' hs => ⟨trivial, step_ok s hd s' hs⟩)
      trivial 0 n]
  exact MemIf.obeysA_recs memIf (memOf img) _ [] (recsOK img n)

end LIFT.CommitToy
