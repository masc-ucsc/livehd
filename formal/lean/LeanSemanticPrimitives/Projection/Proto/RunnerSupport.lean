/-
# The probes' runner support

The runner scaffolding (stimulus, edge schedules, outcomes, timed stages) moved to
`Projection/RunnerSupport.lean`, so that the drivers import no `Proto` module. The probes
(`total_probe`, `gen_probe`, `s0_grid`, `s1_identity`, `s2_probe`, `s2a_probe`, `s3_probe`,
`ab_probe`, `residual_census`) import this module, which brings that one and the prototypes they
use (`VariantExec`: the total variant run through `mixDriver`).
-/
import LeanSemanticPrimitives.Projection.RunnerSupport
import LeanSemanticPrimitives.Projection.Proto.VariantExec
