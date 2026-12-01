/-
# B1 instantiated at the total variant `hwSVarT`

The total traversals, the total rewrite, the variant program `hwSVarT` and its resolution and BTA
(`hwAPVarT`), with their kernel-checked facts, moved to `Projection/RewriteTotal.lean` (the
library: the memory route's variant and the scalar route's drivers use them), which this module
imports. What stays here is what only the prototypes use: B1 instantiated at `hwSVarT` (it needs
`VariantTransport.lean`'s congruence, `SEval_congr`), and the `BEq` instance `proto_probe
--rewrite-agree` compares with.
-/
import LeanSemanticPrimitives.Projection.RewriteTotal
import LeanSemanticPrimitives.Projection.Proto.VariantTransport

namespace Projection
namespace ProtoVar

open Projection.Surface

-- Needed only to COMPARE the total traversals against the executable `partial`
-- ones in `proto_probe --rewrite-agree`.  No proof below uses it.
deriving instance BEq for Projection.Surface.SExp

/-- The replacement is name-preserving and the identity off `main`, which is
what B1's table lemma needs. -/
theorem sFn_hwSVarT (f : String) (hne : f ≠ "main") : sFn hwSVarT f = sFn Hw.hwS f := by
  unfold hwSVarT
  cases hp : rewrittenT with
  | none   => simp only [hp]
  | some p =>
      simp only [hp]
      by_cases hok : p.2.ok = true
      · rw [if_pos hok]
        refine sFn_mapF (fun h => ?_) (fun h hh => ?_) f hne
        · by_cases hn : h.name == "main" <;> simp [hn]
        · have : ¬(h.name = "main") := hh
          simp [this]
      · rw [if_neg hok]

/-- B1, for the program the proof target actually uses. -/
theorem SEval_hwSVarT_of_hwS {σ : SEnv} {e : SExp} {v : Val}
    (hnm : noMainCallB e = true) (h : SEval Hw.hwS σ e v) : SEval hwSVarT σ e v :=
  SEval_congr (fun f hne => sFn_hwSVarT f hne) MainFreeFuns_hwS _ _ _ hnm h

theorem SEvalList_hwSVarT_of_hwS {σ : SEnv} {es : List SExp} {vs : List Val}
    (hnm : noMainCallL es = true) (h : SEvalList Hw.hwS σ es vs) :
    SEvalList hwSVarT σ es vs :=
  SEvalList_congr (fun f hne => sFn_hwSVarT f hne) MainFreeFuns_hwS _ _ _ hnm h

end ProtoVar
end Projection
