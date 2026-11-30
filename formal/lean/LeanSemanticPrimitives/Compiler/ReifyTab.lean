/-
# Translation validation's step with memories as tables

A reified step (`ReifyGen`'s `reify_design_chunked`) keeps each memory image as the certificate
semantics does, a function `Int → BV`: a write is `rmemWriteV`, a new function in front of the
old one, made whether the write is enabled or not. So every step adds a layer to every written
memory, and a read walks back through every layer since the image was last rebuilt (`traceRun`
compacts every 256 cycles).

With `tables`, the reified step keeps each memory as vc's table (`ResidualFlat.FMem`): a write
updates one word of its table (`FMem.write`), a disabled write returns the table it was given,
and a read is two array reads at any age. The step works on vc's table values (`FVal`,
`SlotEnvF`, `RuntimeStateF`); its memory operators are the value-level forms below, which are
`denoteExprF`'s memory cases (so a chunk is `runBindingsF` of its bindings by unfolding), and
its next state is `stepOfEnvF`'s.

`denoteResidualF_abs` is the equality the per-design proof ends in: the table step, read
through `absRes`/`absS` (`FMem.read`), is `denoteResidual`'s step from the state the tables
stand for. It rests on vc's `denoteExprF_abs` (`FMem.read_write`, `FMem.read_load`),
`sourceValueF_abs` and `stepOfEnvF_abs`.

Mathlib-free: the TV drivers run it.
-/
import LeanSemanticPrimitives.Projection.AxiomGate
import LeanSemanticPrimitives.Compiler.ResidualFlat

namespace Compiler
namespace ResidualFlat

open Residual

/-! ## Operand reads and memory operators on tables, as `denoteExprF` computes them

Each is one compiled function the generated chunks call. vc's `refBVF` and `refMemF` are
`@[inline]`, which suits vc's evaluator (one copy); in a reified step, inlined into every operand
of every binding, they made VX_core's generated C four times the size of the function form's
(267 MB against 67 MB) and its compile take over ten minutes. -/

/-- `refBVF`, as one function. -/
@[noinline] def tvBV (env : SlotEnvF) (r : Nat) : BV := refBVF env r

/-- `refMemF`, as one function. -/
@[noinline] def tvMem (env : SlotEnvF) (r : Nat) : FMem := refMemF env r

/-- `rmemReadV` on a table. -/
def rmemReadF (w : Nat) (m : FMem) (a en : BV) : BV :=
  if bv_uint en = 0 then mk_bv w 0 else bv_resize w (m.read (bv_uint a))

/-- `rmemWriteV` on a table: the table itself when disabled, one word written when enabled. -/
def rmemWriteF (m : FMem) (a d en : BV) : FMem :=
  if bv_uint en = 0 then m else m.write (bv_uint a) d

/-- `rmemWriteBEV` on a table. -/
def rmemWriteBEF (w : Nat) (m : FMem) (a d be : BV) (bw : Nat) : FMem :=
  if bv_uint be = 0 then m
  else m.write (bv_uint a) (rMaskedUpdateV w (m.read (bv_uint a)) d be bw)

/-- `rmemLoadV` on a table. -/
def rmemLoadF (w n : Nat) (m : FMem) (bus en : BV) : FMem :=
  if bv_uint en = 0 then m else FMem.load w n m bus

/-- `rmemToBusV` on a table. -/
def rmemToBusF (w n : Nat) (m : FMem) : BV := rmemToBusV w n m.read

/-! ## The binding walk, the sources and the step on tables -/

/-- `runBindings` on tables. -/
def runBindingsF : List ResidualBinding → SlotEnvF → SlotEnvF
  | [], env => env
  | b :: bs, env => runBindingsF bs (env.push (denoteExprF env b.rhs))

theorem runBindingsF_append (bs cs : List ResidualBinding) (env : SlotEnvF) :
    runBindingsF (bs ++ cs) env = runBindingsF cs (runBindingsF bs env) := by
  induction bs generalizing env with
  | nil => rfl
  | cons b bs ih => simp only [List.cons_append, runBindingsF, ih]

/-- **The walk on tables is the walk** on the environment the tables stand for. -/
theorem runBindingsF_abs : ∀ (bs : List ResidualBinding) (env : SlotEnvF),
    absEnv (runBindingsF bs env) = runBindings bs (absEnv env)
  | [], _ => rfl
  | b :: bs, env => by
    simp only [runBindingsF, runBindings]
    rw [runBindingsF_abs bs, absEnv_push, denoteExprF_abs]

/-- `sourceEnvArr` on tables. -/
def sourceEnvF (srcs : Array SourceDesc) (i : RuntimeInput) (s : RuntimeStateF) : SlotEnvF :=
  srcs.map (sourceValueF i s)

theorem sourceEnvF_abs (srcs : Array SourceDesc) (i : RuntimeInput) (s : RuntimeStateF) :
    absEnv (sourceEnvF srcs i s) = sourceEnvArr srcs i (absS s) := by
  simp only [absEnv, sourceEnvF, sourceEnvArr, Array.map_map]
  congr 1
  funext sd
  exact sourceValueF_abs i s sd

/-- A flop's old value in a table state, as one function (`flopAt`'s reason). -/
@[reducible] def flopAtF (st : RuntimeStateF) (j : Nat) : Option BV := st.flops[j]?

/-- A memory's held table, as one function (`memAt`'s reason). -/
@[reducible] def memAtF (st : RuntimeStateF) (k : Nat) : FMem := st.mems[k]?.getD FMem.zero

/-- `denoteResidual` on tables: the sources, the binding walk, then `stepOfEnvF`. -/
def denoteResidualF (R : ResidualProgram) (e : ClockEdges) (i : RuntimeInput) (s : RuntimeStateF) :
    Array BV × RuntimeStateF :=
  stepOfEnvF R (runBindingsF R.bindings.toList (sourceEnvF R.sources i s)) e s

/-- `stepOfEnvF` reads a program's outputs, flop updates and memory updates and nothing else:
two programs with the same three give the same step. -/
theorem stepOfEnvF_congr {R R' : ResidualProgram} (ho : R.outputs = R'.outputs)
    (hf : R.flopUpdates = R'.flopUpdates) (hm : R.memoryUpdates = R'.memoryUpdates)
    (env : SlotEnvF) (e : ClockEdges) (s : RuntimeStateF) :
    stepOfEnvF R env e s = stepOfEnvF R' env e s := by
  simp only [stepOfEnvF, ho, hf, hm]

/-- **The step on tables is `denoteResidual`'s step**, read through the tables, from the state
the tables stand for. -/
theorem denoteResidualF_abs (R : ResidualProgram) (e : ClockEdges) (i : RuntimeInput)
    (s : RuntimeStateF) : absRes (denoteResidualF R e i s) = denoteResidual R e i (absS s) := by
  rw [denoteResidualF, stepOfEnvF_abs, runBindingsF_abs, sourceEnvF_abs]
  rfl

end ResidualFlat
end Compiler

#audit_axioms Compiler.ResidualFlat.runBindingsF_abs
#audit_axioms Compiler.ResidualFlat.denoteResidualF_abs
