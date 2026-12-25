/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate for the legacy model's fast forms

Every `@[csimp]` theorem of `Translation/LegacyFast` swaps a fast form into the compiled legacy
model, so each must be a real proof. Each line here is `#audit_axioms` (`Projection.AxiomGate`):
it prints the axioms in `#print axioms`' format (from its own walk of the declarations) and fails
the build on any axiom outside `propext`, `Classical.choice`, `Quot.sound` (a `sorry`, a
`native_decide`, a declared axiom). The last command
fails the build when LegacyFast declares a `@[csimp]` theorem that is not listed here, or when a
name listed here is not one, so a new fast form cannot skip the gate. `.build-proj.sh` builds this
module (Mathlib-free), and the quick tier runs `.build-proj.sh`.

This is a module of its own because LegacyFast is linked into every legacy driver: importing the
gate (`Lean.Elab.Command`) there would link Lean's front end into each of them.

The theorems of `Translation/LegacyMem` (the model's memories as data: what each operation reads,
and that two memories reading the same are equal) are gated here too, after the `@[csimp]` list.
-/
import LeanSemanticPrimitives.Translation.LegacyFast
import LeanSemanticPrimitives.Translation.LegacyMem
import LeanSemanticPrimitives.Projection.AxiomGate
import Lean.Compiler.CSimpAttr

#audit_axioms LegacyFast.ofNat_eq_fast
#audit_axioms LegacyFast.ofInt_eq_fast
#audit_axioms LegacyFast.toInt_eq_fast
#audit_axioms LegacyFast.bv_zext_eq_fast
#audit_axioms LegacyFast.bv_sext_eq_fast
#audit_axioms LegacyFast.bitvec_nonzero_eq_fast
#audit_axioms LegacyFast.sem_get_mask_eq_fast
#audit_axioms LegacyFast.sshiftRight_eq_fast
#audit_axioms LegacyFast.sem_sra_eq_fast
#audit_axioms LegacyFast.add_eq_fast
#audit_axioms LegacyFast.instAdd_eq_fast
#audit_axioms LegacyFast.sub_eq_fast
#audit_axioms LegacyFast.instSub_eq_fast
#audit_axioms LegacyFast.mul_eq_fast
#audit_axioms LegacyFast.instMul_eq_fast
#audit_axioms LegacyFast.neg_eq_fast
#audit_axioms LegacyFast.instNeg_eq_fast
#audit_axioms LegacyFast.not_eq_fast
#audit_axioms LegacyFast.instComplement_eq_fast
#audit_axioms shiftLeft_eq_fast
#audit_axioms instHShiftLeftNat_eq_fast
#audit_axioms LegacyFast.sem_udiv_eq_fast
#audit_axioms LegacyFast.mem_load_eq_fast
#audit_axioms LegacyFast.mem_to_bus_eq_fast
#audit_axioms LegacyFast.byte_mask_word_eq_fast
#audit_axioms LegacyFast.masked_word_update_eq_fast
#audit_axioms mem_write_be_eq_fast

open Lean Elab Command in
/-- Fails unless the `@[csimp]` theorems declared in `Translation/LegacyFast` are exactly the
names given. -/
elab "#legacy_fast_csimps_are " ids:ident* : command => do
  let env ← getEnv
  let some idx := env.getModuleIdx? `LeanSemanticPrimitives.Translation.LegacyFast
    | throwError "LeanSemanticPrimitives.Translation.LegacyFast is not imported"
  let st := Compiler.CSimp.ext.getState env
  let declared := env.header.moduleData[idx.toNat]!.constNames.filter (st.thmNames.contains ·)
  let listed := ids.map (·.getId)
  let missing := declared.filter (!listed.contains ·)
  let extra := listed.filter (!declared.contains ·)
  unless missing.isEmpty do
    logError m!"@[csimp] theorems of LegacyFast with no #audit_axioms line: {missing.toList}"
  unless extra.isEmpty do
    logError m!"listed but not a @[csimp] theorem of LegacyFast: {extra.toList}"
  logInfo m!"LegacyFast: {declared.size} @[csimp] theorems, each gated above"

#legacy_fast_csimps_are
  LegacyFast.ofNat_eq_fast
  LegacyFast.ofInt_eq_fast
  LegacyFast.toInt_eq_fast
  LegacyFast.bv_zext_eq_fast
  LegacyFast.bv_sext_eq_fast
  LegacyFast.bitvec_nonzero_eq_fast
  LegacyFast.sem_get_mask_eq_fast
  LegacyFast.sshiftRight_eq_fast
  LegacyFast.sem_sra_eq_fast
  LegacyFast.add_eq_fast
  LegacyFast.instAdd_eq_fast
  LegacyFast.sub_eq_fast
  LegacyFast.instSub_eq_fast
  LegacyFast.mul_eq_fast
  LegacyFast.instMul_eq_fast
  LegacyFast.neg_eq_fast
  LegacyFast.instNeg_eq_fast
  LegacyFast.not_eq_fast
  LegacyFast.instComplement_eq_fast
  shiftLeft_eq_fast
  instHShiftLeftNat_eq_fast
  LegacyFast.sem_udiv_eq_fast
  LegacyFast.mem_load_eq_fast
  LegacyFast.mem_to_bus_eq_fast
  LegacyFast.byte_mask_word_eq_fast
  LegacyFast.masked_word_update_eq_fast
  mem_write_be_eq_fast

-- Translation/LegacyMem: the model's memories as data
#audit_axioms LMem.Raw.read_write
#audit_axioms LMem.loadTable_get
#audit_axioms LMem.Raw.read_load
#audit_axioms LMem.read_ofFn
#audit_axioms LMem.read_write
#audit_axioms LMem.read_writeBE
#audit_axioms LMem.read_load
#audit_axioms LMem.ext
#audit_axioms LMem.ofFn_read
#audit_axioms LMem.writeIf_eq
#audit_axioms LMem.writeBEIf_eq
#audit_axioms LMem.loadIf_eq
