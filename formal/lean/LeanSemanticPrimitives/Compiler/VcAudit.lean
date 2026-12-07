/-
# The axiom gate for vc's chain to `interpretDesign`, Mathlib-free half

vc's engine is `interpretDesign`'s through a chain of theorems in two builds. The Mathlib-free
links are gated here; their own modules only PRINT their axioms (`#print axioms`), or nothing.
Each line is `#audit_axioms` (`Projection.AxiomGate`): it prints the axioms in `#print axioms`'
format (from its own walk of the declarations) and fails the build on any axiom outside `propext`,
`Classical.choice`, `Quot.sound` (a `sorry`, a `native_decide`, a declared axiom). `.build-proj.sh`
builds it (a root).

- `ResidualOpt.validate_sound`, `ResidualOpt.optimize_correct` (`ResidualOptSound`): a program
  the optimizer's certificate validates, and so the optimizer's program, denotes what the
  original denotes;
- `Engine.Sound.of_ref_eq` (`Engine`): a sound engine stays sound against an equal reference,
  the step that turns `denoteResidual` into `interpretDesign`;
- `vcFullEngine_sound` (`VcEngine`): the full-step engine (`inc:off`, or a program that is not
  well-ordered) is sound against `denoteResidual`. `VcEngine` gates the other three vc engines.

The rest of the chain is gated where it is built: `vcEngine_sound`, `vcEvFunEngine_sound`,
`vcScanEngine_sound` in `VcEngine`; `EngineSelector_vc_sound` in
`pass/lean/tools/HDLProof/Run/Engine.lean`; on the lake side (Mathlib), `compileOp_correct`,
`compileGraph_correct`, `compileDesign_correct`, `compileAndRun_correct` and every theorem of
`CompileOpt` in `CompileOpt`, and `EngineSelector_vc_sound_interp` in
`HDLProof/Run/EngineInterp.lean`.
-/
import LeanSemanticPrimitives.Projection.AxiomGate
import LeanSemanticPrimitives.Compiler.ResidualOptSound
import LeanSemanticPrimitives.Compiler.Engine
import LeanSemanticPrimitives.Compiler.VcEngine

#audit_axioms Compiler.ResidualOpt.validate_sound
#audit_axioms Compiler.ResidualOpt.optimize_correct
#audit_axioms Compiler.Engine.Sound.of_ref_eq
#audit_axioms Compiler.vcFullEngine_sound
