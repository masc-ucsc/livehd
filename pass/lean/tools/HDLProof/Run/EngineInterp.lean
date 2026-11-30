/-
# vc's engine, as `EngineSelector` returns it, is `interpretDesign`'s

`EngineSelector_vc_sound` (`Run/Engine`, Mathlib-free) says vc's engine is sound against
`denoteResidual` of the program `compileDesign` gave, optimized unless `opt:off`.
`compileDesign_correct` and `compileOpt_correct` (`Compiler/CompileOpt`) say that program's
denotation is `interpretDesign`'s. They live in two builds, so this module joins them:

- `EngineSelector_vc_sound_interp`: with `k.route = .vc`, whatever `EngineSelector D k` returns
  is sound against `interpretDesign D`, for every vc mode (`opt:off`, `inc:off`, `inc:scan`,
  `mem:fun`), with no hypothesis about the design;
- `EngineSelector_vc_moore_sound_interp`: the same for its Moore closed loop's engine
  (`SelectedEngine.mooreEngine`), on any cone plan.

Lake side only: it imports Mathlib through `Compiler/CompileOpt`. `.build-proj.sh` never builds
it (no root imports it, and `lean_modules.py` refuses a Mathlib import); `lake build
HDLProof.Run.EngineInterp` does (the full test tier, `pass/lean/tools/tests/run_tier.sh full`),
with the `HDLProof` library of `formal/lean/lakefile.toml`. Its `#audit_axioms` lines fail that
build on any axiom outside `propext`, `Classical.choice` and `Quot.sound`.
-/
import HDLProof.Run.Engine
import LeanSemanticPrimitives.Compiler.CompileOpt
import LeanSemanticPrimitives.Projection.AxiomGate

namespace HDLProof
namespace Run

open Compiler Compiler.Direct

/-- vc's program, optimized or not, denotes `interpretDesign`. -/
theorem vcProgram_correct {D : DesignCert} {R0 : ResidualProgram} (c : Bool)
    (hc : compileDesign D = .ok R0) :
    ∀ e i s, denoteResidual (if c then ResidualOpt.optimize R0 else R0) e i s
      = interpretDesign D e i s := by
  intro e i s
  cases c
  · exact compileDesign_correct D R0 hc e i s
  · exact compileOpt_correct D R0 hc e i s

/-- **vc's engine, as `EngineSelector` returns it, is sound against `interpretDesign`**:
`EngineSelector_vc_sound` and `compileDesign_correct` / `compileOpt_correct` in one statement. -/
theorem EngineSelector_vc_sound_interp {D : DesignCert} {k : Knobs} {b : SelectedEngine}
    (hr : k.route = .vc) (h : EngineSelector D k = .ok b) : b.engine.Sound (interpretDesign D) := by
  obtain ⟨R0, hc, hs⟩ := EngineSelector_vc_sound hr h
  exact hs.of_ref_eq (vcProgram_correct k.vcOpt hc)

/-- The engine a Moore closed loop runs on vc (`EngineSelector_vc_moore_sound`) is sound against
`interpretDesign`. -/
theorem EngineSelector_vc_moore_sound_interp {D : DesignCert} {k : Knobs} {b : SelectedEngine}
    (hr : k.route = .vc) (h : EngineSelector D k = .ok b) (p : Moore.ConePlan) :
    (b.mooreEngine p).Sound (interpretDesign D) := by
  obtain ⟨R0, hc, hs⟩ := EngineSelector_vc_moore_sound hr h p
  exact hs.of_ref_eq (vcProgram_correct k.vcOpt hc)

end Run
end HDLProof

#audit_axioms HDLProof.Run.EngineSelector_vc_sound_interp
#audit_axioms HDLProof.Run.EngineSelector_vc_moore_sound_interp
