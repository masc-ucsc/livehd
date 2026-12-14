/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The toy profile's certificate C_toy, evaluated (milestone M3c's self-test)

C_toy (`CommitToyCert.lean`, written by `commit_cert/toy_cp.py`) on every commit state that is not
halted, every order and every response, by evaluating `interpretDesign` in the kernel (`decide +kernel`):
the event is allowed, presents `Obs.ints` of what `LIFT.Commit.spec CommitToy.sem 2` presents, and steps
to its next state (`toy_interp`). The 12,288 next-state cases and 3,072 output cases are checked in 96
declarations (`next_<phase>_<pc>_<order>`, `out_<phase>_<pc>_<order>`), each small enough for the
kernel's memory. `CommitToyRTL.lean` builds on it. Mathlib-free.
-/
import LIFT.CommitToy
import LIFT.CommitToyCert
import LeanSemanticPrimitives.Translation.OpSpec

namespace LIFT.CommitToy

open HDLProof HDLProof.Sym HDLProof.Kit HDLProof.Check Compiler Projection Projection.MemProjection
  Projection.Hw Projection.HwMem LIFT.Commit

/-! ## C_toy, the toy profile's commit-level certificate -/

/-- The phase as C_toy's `ph` flop. -/
def phCode : Phase → BitVec 2
  | .fetch => 0
  | .mem => 1
  | .wb => 2
  | .halt => 3

/-- The spec state a commit state and its order stand for: C_toy's flops ph, pc, insn, ld, acc, ord. -/
def toyState (s : St TA 2 2 × BitVec 2) : StateM :=
  flopSt [OpSpec.enc (phCode s.1.ph), OpSpec.enc s.1.a.pc, OpSpec.enc s.1.insn, OpSpec.enc s.1.ld,
    OpSpec.enc s.1.a.acc, OpSpec.enc s.2]

/-- C_toy's channel `c`: the response on input 1, allowed when output 0 is set, presents outputs 1..9. -/
def toyChan : ChanS := { respIn := [1], allow := { out := 0, nz := true }, obsOut := [1, 2, 3, 4, 5, 6, 7, 8, 9] }

/-- C_toy's map as `sym_refmap specfacts` builds it (only its spec side, `SameSpec`, matters here). -/
def toySpec : RefMapSpec :=
  { inv := { conjs := [], hyps := [], split := [], asmOut := none, asmIn := [], fuel := 75, inW := [1, 2],
             L := { fws := [2, 2, 2, 2, 2, 2], mds := [] } },
    R0 := 1, active := none, alpha := [0, 0, 0, 0, 0, 0], init := [.free, .free, .free, .free, .free, .free],
    chans := [toyChan], slots := [], reqs := [], groups := [[0], [1], [2], [3], [4], [5]], hyps := [],
    split := none, fuelS := 75, specInW := [1, 2], LS := { fws := [2, 2, 2, 2, 2, 2], mds := [] } }

/-- A commit state and an order from small numbers (the phase not halted). -/
def mkSt (ph : Fin 3) (pc insn ld acc o : Fin 4) : St TA 2 2 × BitVec 2 :=
  (⟨[Phase.fetch, Phase.mem, Phase.wb][ph], ⟨BitVec.ofFin pc, BitVec.ofFin acc⟩, BitVec.ofFin insn, BitVec.ofFin ld⟩,
    BitVec.ofFin o)

/-- C_toy's next state on a commit state and a response is the commit spec's (one case). -/
def NextOK (ph : Fin 3) (pc o insn ld acc rv : Fin 4) : Prop :=
  flopSt (((interpretDesign toyC_designCert (edgesAll toyC_designCert)
      (specIn [1, 2] toyChan [(rv.val : Int)]) (StateM.denote (toyState (mkSt ph pc insn ld acc o)))).nextState.flops.toList.take 6).map normBV)
    = toyState ((spec sem 2).δ (mkSt ph pc insn ld acc o) () (BitVec.ofFin rv))

/-- C_toy allows the event and presents `Obs.ints` of what the commit spec presents (one case). -/
def OutOK (ph : Fin 3) (pc o insn ld acc : Fin 4) : Prop :=
  propBit (interpretDesign toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
      (StateM.denote (toyState (mkSt ph pc insn ld acc o)))).outputs toyChan.allow = true
    ∧ outVals (interpretDesign toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
      (StateM.denote (toyState (mkSt ph pc insn ld acc o)))).outputs toyChan.obsOut
      = ((spec sem 2).out (mkSt ph pc insn ld acc o) ()).ints

instance (ph : Fin 3) (pc o insn ld acc rv : Fin 4) : Decidable (NextOK ph pc o insn ld acc rv) := by
  unfold NextOK; infer_instance
instance (ph : Fin 3) (pc o insn ld acc : Fin 4) : Decidable (OutOK ph pc o insn ld acc) := by
  unfold OutOK; infer_instance

theorem fin3_all {P : Fin 3 → Prop} (h0 : P 0) (h1 : P 1) (h2 : P 2) : ∀ i, P i
  | ⟨0, _⟩ => h0
  | ⟨1, _⟩ => h1
  | ⟨2, _⟩ => h2
  | ⟨_ + 3, h⟩ => absurd h (by omega)

theorem fin4_all {P : Fin 4 → Prop} (h0 : P 0) (h1 : P 1) (h2 : P 2) (h3 : P 3) : ∀ i, P i
  | ⟨0, _⟩ => h0
  | ⟨1, _⟩ => h1
  | ⟨2, _⟩ => h2
  | ⟨3, _⟩ => h3
  | ⟨_ + 4, h⟩ => absurd h (by omega)

-- The cases, by evaluating `interpretDesign` in the kernel, one declaration per phase, pc and order (256
-- next-state cases, 64 output cases each), so that the kernel's memory stays small.
theorem next_0_0_0 : ∀ insn ld acc rv, NextOK 0 0 0 insn ld acc rv := by decide +kernel
theorem out_0_0_0 : ∀ insn ld acc, OutOK 0 0 0 insn ld acc := by decide +kernel
theorem next_0_0_1 : ∀ insn ld acc rv, NextOK 0 0 1 insn ld acc rv := by decide +kernel
theorem out_0_0_1 : ∀ insn ld acc, OutOK 0 0 1 insn ld acc := by decide +kernel
theorem next_0_0_2 : ∀ insn ld acc rv, NextOK 0 0 2 insn ld acc rv := by decide +kernel
theorem out_0_0_2 : ∀ insn ld acc, OutOK 0 0 2 insn ld acc := by decide +kernel
theorem next_0_0_3 : ∀ insn ld acc rv, NextOK 0 0 3 insn ld acc rv := by decide +kernel
theorem out_0_0_3 : ∀ insn ld acc, OutOK 0 0 3 insn ld acc := by decide +kernel
theorem next_0_1_0 : ∀ insn ld acc rv, NextOK 0 1 0 insn ld acc rv := by decide +kernel
theorem out_0_1_0 : ∀ insn ld acc, OutOK 0 1 0 insn ld acc := by decide +kernel
theorem next_0_1_1 : ∀ insn ld acc rv, NextOK 0 1 1 insn ld acc rv := by decide +kernel
theorem out_0_1_1 : ∀ insn ld acc, OutOK 0 1 1 insn ld acc := by decide +kernel
theorem next_0_1_2 : ∀ insn ld acc rv, NextOK 0 1 2 insn ld acc rv := by decide +kernel
theorem out_0_1_2 : ∀ insn ld acc, OutOK 0 1 2 insn ld acc := by decide +kernel
theorem next_0_1_3 : ∀ insn ld acc rv, NextOK 0 1 3 insn ld acc rv := by decide +kernel
theorem out_0_1_3 : ∀ insn ld acc, OutOK 0 1 3 insn ld acc := by decide +kernel
theorem next_0_2_0 : ∀ insn ld acc rv, NextOK 0 2 0 insn ld acc rv := by decide +kernel
theorem out_0_2_0 : ∀ insn ld acc, OutOK 0 2 0 insn ld acc := by decide +kernel
theorem next_0_2_1 : ∀ insn ld acc rv, NextOK 0 2 1 insn ld acc rv := by decide +kernel
theorem out_0_2_1 : ∀ insn ld acc, OutOK 0 2 1 insn ld acc := by decide +kernel
theorem next_0_2_2 : ∀ insn ld acc rv, NextOK 0 2 2 insn ld acc rv := by decide +kernel
theorem out_0_2_2 : ∀ insn ld acc, OutOK 0 2 2 insn ld acc := by decide +kernel
theorem next_0_2_3 : ∀ insn ld acc rv, NextOK 0 2 3 insn ld acc rv := by decide +kernel
theorem out_0_2_3 : ∀ insn ld acc, OutOK 0 2 3 insn ld acc := by decide +kernel
theorem next_0_3_0 : ∀ insn ld acc rv, NextOK 0 3 0 insn ld acc rv := by decide +kernel
theorem out_0_3_0 : ∀ insn ld acc, OutOK 0 3 0 insn ld acc := by decide +kernel
theorem next_0_3_1 : ∀ insn ld acc rv, NextOK 0 3 1 insn ld acc rv := by decide +kernel
theorem out_0_3_1 : ∀ insn ld acc, OutOK 0 3 1 insn ld acc := by decide +kernel
theorem next_0_3_2 : ∀ insn ld acc rv, NextOK 0 3 2 insn ld acc rv := by decide +kernel
theorem out_0_3_2 : ∀ insn ld acc, OutOK 0 3 2 insn ld acc := by decide +kernel
theorem next_0_3_3 : ∀ insn ld acc rv, NextOK 0 3 3 insn ld acc rv := by decide +kernel
theorem out_0_3_3 : ∀ insn ld acc, OutOK 0 3 3 insn ld acc := by decide +kernel
theorem next_1_0_0 : ∀ insn ld acc rv, NextOK 1 0 0 insn ld acc rv := by decide +kernel
theorem out_1_0_0 : ∀ insn ld acc, OutOK 1 0 0 insn ld acc := by decide +kernel
theorem next_1_0_1 : ∀ insn ld acc rv, NextOK 1 0 1 insn ld acc rv := by decide +kernel
theorem out_1_0_1 : ∀ insn ld acc, OutOK 1 0 1 insn ld acc := by decide +kernel
theorem next_1_0_2 : ∀ insn ld acc rv, NextOK 1 0 2 insn ld acc rv := by decide +kernel
theorem out_1_0_2 : ∀ insn ld acc, OutOK 1 0 2 insn ld acc := by decide +kernel
theorem next_1_0_3 : ∀ insn ld acc rv, NextOK 1 0 3 insn ld acc rv := by decide +kernel
theorem out_1_0_3 : ∀ insn ld acc, OutOK 1 0 3 insn ld acc := by decide +kernel
theorem next_1_1_0 : ∀ insn ld acc rv, NextOK 1 1 0 insn ld acc rv := by decide +kernel
theorem out_1_1_0 : ∀ insn ld acc, OutOK 1 1 0 insn ld acc := by decide +kernel
theorem next_1_1_1 : ∀ insn ld acc rv, NextOK 1 1 1 insn ld acc rv := by decide +kernel
theorem out_1_1_1 : ∀ insn ld acc, OutOK 1 1 1 insn ld acc := by decide +kernel
theorem next_1_1_2 : ∀ insn ld acc rv, NextOK 1 1 2 insn ld acc rv := by decide +kernel
theorem out_1_1_2 : ∀ insn ld acc, OutOK 1 1 2 insn ld acc := by decide +kernel
theorem next_1_1_3 : ∀ insn ld acc rv, NextOK 1 1 3 insn ld acc rv := by decide +kernel
theorem out_1_1_3 : ∀ insn ld acc, OutOK 1 1 3 insn ld acc := by decide +kernel
theorem next_1_2_0 : ∀ insn ld acc rv, NextOK 1 2 0 insn ld acc rv := by decide +kernel
theorem out_1_2_0 : ∀ insn ld acc, OutOK 1 2 0 insn ld acc := by decide +kernel
theorem next_1_2_1 : ∀ insn ld acc rv, NextOK 1 2 1 insn ld acc rv := by decide +kernel
theorem out_1_2_1 : ∀ insn ld acc, OutOK 1 2 1 insn ld acc := by decide +kernel
theorem next_1_2_2 : ∀ insn ld acc rv, NextOK 1 2 2 insn ld acc rv := by decide +kernel
theorem out_1_2_2 : ∀ insn ld acc, OutOK 1 2 2 insn ld acc := by decide +kernel
theorem next_1_2_3 : ∀ insn ld acc rv, NextOK 1 2 3 insn ld acc rv := by decide +kernel
theorem out_1_2_3 : ∀ insn ld acc, OutOK 1 2 3 insn ld acc := by decide +kernel
theorem next_1_3_0 : ∀ insn ld acc rv, NextOK 1 3 0 insn ld acc rv := by decide +kernel
theorem out_1_3_0 : ∀ insn ld acc, OutOK 1 3 0 insn ld acc := by decide +kernel
theorem next_1_3_1 : ∀ insn ld acc rv, NextOK 1 3 1 insn ld acc rv := by decide +kernel
theorem out_1_3_1 : ∀ insn ld acc, OutOK 1 3 1 insn ld acc := by decide +kernel
theorem next_1_3_2 : ∀ insn ld acc rv, NextOK 1 3 2 insn ld acc rv := by decide +kernel
theorem out_1_3_2 : ∀ insn ld acc, OutOK 1 3 2 insn ld acc := by decide +kernel
theorem next_1_3_3 : ∀ insn ld acc rv, NextOK 1 3 3 insn ld acc rv := by decide +kernel
theorem out_1_3_3 : ∀ insn ld acc, OutOK 1 3 3 insn ld acc := by decide +kernel
theorem next_2_0_0 : ∀ insn ld acc rv, NextOK 2 0 0 insn ld acc rv := by decide +kernel
theorem out_2_0_0 : ∀ insn ld acc, OutOK 2 0 0 insn ld acc := by decide +kernel
theorem next_2_0_1 : ∀ insn ld acc rv, NextOK 2 0 1 insn ld acc rv := by decide +kernel
theorem out_2_0_1 : ∀ insn ld acc, OutOK 2 0 1 insn ld acc := by decide +kernel
theorem next_2_0_2 : ∀ insn ld acc rv, NextOK 2 0 2 insn ld acc rv := by decide +kernel
theorem out_2_0_2 : ∀ insn ld acc, OutOK 2 0 2 insn ld acc := by decide +kernel
theorem next_2_0_3 : ∀ insn ld acc rv, NextOK 2 0 3 insn ld acc rv := by decide +kernel
theorem out_2_0_3 : ∀ insn ld acc, OutOK 2 0 3 insn ld acc := by decide +kernel
theorem next_2_1_0 : ∀ insn ld acc rv, NextOK 2 1 0 insn ld acc rv := by decide +kernel
theorem out_2_1_0 : ∀ insn ld acc, OutOK 2 1 0 insn ld acc := by decide +kernel
theorem next_2_1_1 : ∀ insn ld acc rv, NextOK 2 1 1 insn ld acc rv := by decide +kernel
theorem out_2_1_1 : ∀ insn ld acc, OutOK 2 1 1 insn ld acc := by decide +kernel
theorem next_2_1_2 : ∀ insn ld acc rv, NextOK 2 1 2 insn ld acc rv := by decide +kernel
theorem out_2_1_2 : ∀ insn ld acc, OutOK 2 1 2 insn ld acc := by decide +kernel
theorem next_2_1_3 : ∀ insn ld acc rv, NextOK 2 1 3 insn ld acc rv := by decide +kernel
theorem out_2_1_3 : ∀ insn ld acc, OutOK 2 1 3 insn ld acc := by decide +kernel
theorem next_2_2_0 : ∀ insn ld acc rv, NextOK 2 2 0 insn ld acc rv := by decide +kernel
theorem out_2_2_0 : ∀ insn ld acc, OutOK 2 2 0 insn ld acc := by decide +kernel
theorem next_2_2_1 : ∀ insn ld acc rv, NextOK 2 2 1 insn ld acc rv := by decide +kernel
theorem out_2_2_1 : ∀ insn ld acc, OutOK 2 2 1 insn ld acc := by decide +kernel
theorem next_2_2_2 : ∀ insn ld acc rv, NextOK 2 2 2 insn ld acc rv := by decide +kernel
theorem out_2_2_2 : ∀ insn ld acc, OutOK 2 2 2 insn ld acc := by decide +kernel
theorem next_2_2_3 : ∀ insn ld acc rv, NextOK 2 2 3 insn ld acc rv := by decide +kernel
theorem out_2_2_3 : ∀ insn ld acc, OutOK 2 2 3 insn ld acc := by decide +kernel
theorem next_2_3_0 : ∀ insn ld acc rv, NextOK 2 3 0 insn ld acc rv := by decide +kernel
theorem out_2_3_0 : ∀ insn ld acc, OutOK 2 3 0 insn ld acc := by decide +kernel
theorem next_2_3_1 : ∀ insn ld acc rv, NextOK 2 3 1 insn ld acc rv := by decide +kernel
theorem out_2_3_1 : ∀ insn ld acc, OutOK 2 3 1 insn ld acc := by decide +kernel
theorem next_2_3_2 : ∀ insn ld acc rv, NextOK 2 3 2 insn ld acc rv := by decide +kernel
theorem out_2_3_2 : ∀ insn ld acc, OutOK 2 3 2 insn ld acc := by decide +kernel
theorem next_2_3_3 : ∀ insn ld acc rv, NextOK 2 3 3 insn ld acc rv := by decide +kernel
theorem out_2_3_3 : ∀ insn ld acc, OutOK 2 3 3 insn ld acc := by decide +kernel

/-- **C_toy on every state that is not halted, every order and every response**, by evaluating
`interpretDesign` in the kernel: the event is allowed, it presents `Obs.ints` of what the commit spec
presents, and the next state is the commit spec's. -/
theorem toy_interp : ∀ (ph : Fin 3) (pc insn ld acc o rv : Fin 4),
    flopSt (((interpretDesign toyC_designCert (edgesAll toyC_designCert)
        (specIn [1, 2] toyChan [(rv.val : Int)]) (StateM.denote (toyState (mkSt ph pc insn ld acc o)))).nextState.flops.toList.take 6).map normBV)
      = toyState ((spec sem 2).δ (mkSt ph pc insn ld acc o) () (BitVec.ofFin rv))
    ∧ propBit (interpretDesign toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
        (StateM.denote (toyState (mkSt ph pc insn ld acc o)))).outputs toyChan.allow = true
    ∧ outVals (interpretDesign toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
        (StateM.denote (toyState (mkSt ph pc insn ld acc o)))).outputs toyChan.obsOut
      = ((spec sem 2).out (mkSt ph pc insn ld acc o) ()).ints := by
  intro ph pc insn ld acc o rv
  have hn : ∀ ph pc o insn ld acc rv, NextOK ph pc o insn ld acc rv :=
    fin3_all (P := fun ph => ∀ pc o insn ld acc rv, NextOK ph pc o insn ld acc rv)
      (fin4_all (fin4_all next_0_0_0 next_0_0_1 next_0_0_2 next_0_0_3) (fin4_all next_0_1_0 next_0_1_1 next_0_1_2 next_0_1_3) (fin4_all next_0_2_0 next_0_2_1 next_0_2_2 next_0_2_3) (fin4_all next_0_3_0 next_0_3_1 next_0_3_2 next_0_3_3))
      (fin4_all (fin4_all next_1_0_0 next_1_0_1 next_1_0_2 next_1_0_3) (fin4_all next_1_1_0 next_1_1_1 next_1_1_2 next_1_1_3) (fin4_all next_1_2_0 next_1_2_1 next_1_2_2 next_1_2_3) (fin4_all next_1_3_0 next_1_3_1 next_1_3_2 next_1_3_3))
      (fin4_all (fin4_all next_2_0_0 next_2_0_1 next_2_0_2 next_2_0_3) (fin4_all next_2_1_0 next_2_1_1 next_2_1_2 next_2_1_3) (fin4_all next_2_2_0 next_2_2_1 next_2_2_2 next_2_2_3) (fin4_all next_2_3_0 next_2_3_1 next_2_3_2 next_2_3_3))
  have ho : ∀ ph pc o insn ld acc, OutOK ph pc o insn ld acc :=
    fin3_all (P := fun ph => ∀ pc o insn ld acc, OutOK ph pc o insn ld acc)
      (fin4_all (fin4_all out_0_0_0 out_0_0_1 out_0_0_2 out_0_0_3) (fin4_all out_0_1_0 out_0_1_1 out_0_1_2 out_0_1_3) (fin4_all out_0_2_0 out_0_2_1 out_0_2_2 out_0_2_3) (fin4_all out_0_3_0 out_0_3_1 out_0_3_2 out_0_3_3))
      (fin4_all (fin4_all out_1_0_0 out_1_0_1 out_1_0_2 out_1_0_3) (fin4_all out_1_1_0 out_1_1_1 out_1_1_2 out_1_1_3) (fin4_all out_1_2_0 out_1_2_1 out_1_2_2 out_1_2_3) (fin4_all out_1_3_0 out_1_3_1 out_1_3_2 out_1_3_3))
      (fin4_all (fin4_all out_2_0_0 out_2_0_1 out_2_0_2 out_2_0_3) (fin4_all out_2_1_0 out_2_1_1 out_2_1_2 out_2_1_3) (fin4_all out_2_2_0 out_2_2_1 out_2_2_2 out_2_2_3) (fin4_all out_2_3_0 out_2_3_1 out_2_3_2 out_2_3_3))
  exact ⟨hn ph pc o insn ld acc rv, ho ph pc o insn ld acc⟩

end LIFT.CommitToy
