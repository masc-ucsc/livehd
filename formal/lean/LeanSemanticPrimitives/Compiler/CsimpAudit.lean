/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate for the `@[csimp]` theorems not gated in an audit module of their own

A `@[csimp]` theorem `@f = @g` makes the compiler emit `g` wherever code compiled after it calls
`f`, so the compiled simulators run `g` on the strength of that theorem alone. If it rested on a
`sorry` or a `native_decide`, they would run unproven code, and `.build-proj.sh` would not
notice: a `sorry` there is a warning, not an error. Each line here is `#audit_axioms`
(`Projection.AxiomGate`): it prints the axioms in `#print axioms`' format (from its own walk of
the declarations) and fails the build on any axiom outside `propext`, `Classical.choice`,
`Quot.sound`.

The lines are every `@[csimp]` theorem of the library that no other module gates. The others are
gated in `Translation/LegacyFastAudit` (the 27 of `Translation/LegacyFast`) and in
`Projection/Audit` (`PVal.shift_eq_shiftFast`, `PEnv.shiftBy_eq_shiftByFast`,
`S3Correct.mixDriver_eq_S3`). `pass/lean/tools/tests/csimp_gate_check.lean` (the quick tier) reads
every `@[csimp]` theorem the built library declares from Lean's own `csimp` extension and fails when
one of them has no `#audit_axioms` line in a built module, so a new one cannot skip the gate.

This module is a root of `.build-proj.sh` (Mathlib-free), which builds it after the modules below,
and no library module or driver imports it: the theorems' own modules stay free of the gate's
`Lean.Elab.Command` import.
-/
import LeanSemanticPrimitives.Translation.FastBV
import LeanSemanticPrimitives.Compiler.FastResidual
import LeanSemanticPrimitives.Compiler.ResidualFast
import LeanSemanticPrimitives.Compiler.MemStepFast
import LeanSemanticPrimitives.Compiler.DirectSemantics
import LeanSemanticPrimitives.Compiler.ResidualInc
import LeanSemanticPrimitives.Compiler.ResidualWork
import LeanSemanticPrimitives.Compiler.Ckpt
import LeanSemanticPrimitives.Projection.EvalFuelArr
import LeanSemanticPrimitives.Projection.DesignEncoding
import LeanSemanticPrimitives.Projection.Proto.PartialEvaluatorSummary
import LeanSemanticPrimitives.Projection.AxiomGate

-- Translation/FastBV: the certificate operators' fast forms
#audit_axioms FastBV.bv_uint_eq_fast
#audit_axioms FastBV.mk_bv_eq_fast
#audit_axioms FastBV.bv_resize_eq_fast
#audit_axioms FastBV.bv_nonzero_eq_fast
#audit_axioms FastBV.bv_bit_eq_fast
#audit_axioms FastBV.bv_bitwise_eq_fast
#audit_axioms FastBV.bv_not_eq_fast
#audit_axioms FastBV.bv_sint_eq_fast
#audit_axioms FastBV.bv_sra_eq_fast
#audit_axioms FastBV.bv_shl_step_eq_fast
#audit_axioms FastBV.bv_get_mask_eq_fast
#audit_axioms FastBV.sextOp_eq_fast
#audit_axioms FastBV.eval_op_eq_fast
#audit_axioms FastBV.cert_mem_read_eq_fast
#audit_axioms FastBV.cert_mem_write_eq_fast
#audit_axioms FastBV.cert_mem_write_be_eq_fast
#audit_axioms FastBV.eval_op_cert_eq_mem

-- Compiler/FastResidual: the residual language's shift, not and sign extension
#audit_axioms FastBV.rshlV_eq_fast
#audit_axioms FastBV.rnotV_eq_fast
#audit_axioms FastBV.rsextV_eq_fast

-- Compiler/ResidualFast: the residual program's denotation
#audit_axioms Compiler.denoteExpr_eq_fast
#audit_axioms Compiler.denoteResidual_eq_fast

-- Compiler/MemStepFast and Compiler/DirectSemantics: the interpreter's and the direct route's step
#audit_axioms Compiler.interpretDesign_eq_fast
#audit_axioms Compiler.Direct.directStepRaw_eq_fast

-- Compiler/ResidualInc and Compiler/ResidualWork: the vc route's incremental and work-list steps
#audit_axioms Compiler.ResidualInc.stepOfEnv_eq_fast
#audit_axioms Compiler.ResidualFlat.evEnvF_eq_work

-- Compiler/Ckpt: restoring a checkpoint
#audit_axioms Compiler.Ckpt.restore_eq_tabled

-- Projection/EvalFuelArr: the object language's evaluator on arrays
#audit_axioms Projection.evalFuel_eq_arr
#audit_axioms Projection.evalFuelList_eq_arr

-- Projection/DesignEncoding: the tail-recursive list codecs
#audit_axioms Projection.encListG_eq_encListGTR
#audit_axioms Projection.decListG_eq_decListGTR

-- Projection/Proto/PartialEvaluatorSummary: the prototype's shifts (the probes importing it run them)
#audit_axioms Projection.ProtoSum.PVal.shift_eq_shiftFast
#audit_axioms Projection.ProtoSum.PEnv.shiftBy_eq_shiftByFast
