/-
# `ReifyProof` — the last mile, as a KERNEL-CHECKED theorem

`reify_design D as F` (in `ReifyGen`) emits the straight-line definition `F` and
stops there.  `Reify.lean`'s header has always described a reifier that emits
"a proof that it equals `denoteResidual R`", but no such proof was ever
generated: the `proof` gate was `na` for every design in the corpus, and the
only per-design theorem that existed — `<Top>_step_correct` in the emitted
certificate — is about `compileAndRun`, i.e. about the COMPILER, and says
nothing about the reified artifact that actually runs.

`prove_reified D as F` closes that gap.  It emits, for the reified `F`:

    F.eq_compileAndRun : ∀ e i st, F e i st = compileAndRun D e i st
    F.correct          : ∀ e i st, F e i st = interpretDesign D e i st

The second is the one that matters: the straight-line definition agrees with the
SOURCE semantics, for every input and every state.  Not sampled — quantified.

## Why the proof has the shape it has

Three facts about kernel reduction decide everything here, and all three were
measured rather than assumed:

  * `compileDesign D` DOES reduce, at least at this size.  The emitted
    certificates say it does not
    (*"`decide` is not usable — `Array.map` is not kernel-reducible"*) and reach
    for `native_decide`, which adds `ofReduceBool` to the axiom set.  That is
    true of `decide`, which must evaluate a `Decidable` instance, but plain
    `rfl` reduces the match directly and succeeds.  So `compilesOk D = true` is
    proved here by `rfl`, and the emitted theorems depend on NO axiom beyond
    `propext`, `Classical.choice` and `Quot.sound`.
  * The `ResidualProgram`'s PROJECTIONS reduce, but evaluating the `Array.map`s
    inside them does not — `Array.map` is well-founded recursion, so the kernel
    will not unfold it.  Hence `R.outputs = D.outputs.map compileOutput` is
    `rfl` (a projection) while `R.outputs.size = 1` is not (a map).  The
    emitted lemmas stop at the projection and let `simp` evaluate the map, which
    it can do on a literal array.
  * `simp` will not reduce `match compileDesign D with ...` on its own, so the
    witness `compileDesign D = .ok R` has to be handed to it explicitly.

That leaves exactly one thing the metaprogram must write out: the compiled
BINDINGS, as a literal, so `runBindings` has a concrete list to walk.  It is
checked by `rfl` against the real compiler output, so a wrong literal is a build
failure rather than a weaker theorem.

## MEASURED ON ONE DESIGN

Everything above is measured on `tima_adder`: 4 nodes, 5 sources, 1 output, no
flops, no memories, and the constructors `rgetMask`, `rsum`, `rand`.  Nothing
here establishes that `rfl` still reduces `compileDesign`, or that this `simp`
call still closes the goal, at 1,436 nodes or 14,860 -- the residual term grows
with the design and both tactics are doing work proportional to it.  `Reify.lean`
exists precisely because the naive version of this proof is quadratic (measured
4.35x per doubling), and `prove_reified` does NOT yet use its step lemmas: it
hands the whole chain to `simp` in one go, which is fine for four bindings and
is the first thing expected to fall over on a large one.  Treat the cost as
unknown above `tima_adder` until it is measured, and expect the step-lemma walk
to be needed.

## What is NOT needed

No per-operator lemmas.  `simp [denoteExpr, CertVal.asBV]` discharges every
constructor uniformly, because `denoteExpr`'s dispatch and the reifier's
`rhsSyntax` name the same value-level function for each one.  `tima_adder`
exercises `rgetMask`, `rsum` and `rand` and needed nothing operator-specific;
the first design with memories or flops will exercise `refMem` and `flopNext`
and may need more, which is why `prove_reified` fails loudly rather than
emitting a weaker theorem.
-/
import LeanSemanticPrimitives.Compiler.CompileDesign
import LeanSemanticPrimitives.Compiler.ReifyGen
import LeanSemanticPrimitives.Compiler.Reify
import LeanSemanticPrimitives.Compiler.SeqCompile
import LeanSemanticPrimitives.Projection.AxiomGate

open Lean Elab Command Meta

namespace Compiler

/-- The axioms a D3 proof may depend on.  Anything else -- `sorryAx` from an
unfinished proof, `ofReduceBool` from `native_decide` -- is a FAILURE, not a
footnote: both would make the theorem claim more than the kernel checked. -/
def d3AllowedAxioms : List Name := [``propext, ``Classical.choice, ``Quot.sound]

namespace ReifyProof

--------------------------------------------------------------------------------
-- Liveness, for the incremental walk
--
-- The walk re-establishes one fact per LIVE produced slot at every step.  Keeping
-- every earlier binding live makes that O(N) facts per step and O(N^2) overall --
-- precisely what the walk exists to avoid -- so the generator has to know when a
-- value is dead.
--
-- Complexity, stated honestly: the walk is O(N * live-cutwidth), where the
-- cutwidth is the largest number of produced slots simultaneously live.  It is
-- NOT universally subquadratic: a design where one early binding feeds every
-- later one keeps that slot live throughout, and a design with a wide
-- reconvergent front has a correspondingly wide cut.  What the analysis buys is
-- that the cost tracks the DATAFLOW rather than the binding count.
--------------------------------------------------------------------------------

/-- Every slot an expression reads, paired with HOW it is read: `true` means as a
memory image (`refMem`), `false` as a bit vector (`refBV`).

The distinction is positional, not a property of the producing binding: a
`rmemRead` reads its first operand as a memory and its address and enable as bit
vectors.  Getting it from the producer's `ty` instead would be wrong for exactly
those positions. -/
def exprRefsTyped : ResidualExpr → Array (ResidualRef × Bool)
  | .rsum _ _ a | .rmult _ a | .rand _ a | .rorBits _ a | .rxor _ a
  | .rredOr _ a | .req _ a | .rshl _ a | .rmuxN _ a => a.map (fun r => (r, false))
  | .rnot _ a => #[(a, false)]
  | .rult _ a b | .rugt _ a b | .rslt _ a b | .rsgt _ a b
  | .rsra _ a b | .rsext _ a b | .rgetMask _ a b
  | .rudiv _ a b | .rsdiv _ a b => #[(a, false), (b, false)]
  | .rmux _ s f t | .rsetMask _ s f t => #[(s, false), (f, false), (t, false)]
  | .rmemRead _ m a e => #[(m, true), (a, false), (e, false)]
  | .rmemWrite m a d e => #[(m, true), (a, false), (d, false), (e, false)]
  | .rmemWriteBE _ _ m a d be => #[(m, true), (a, false), (d, false), (be, false)]
  | .rmemLoad _ _ m b e => #[(m, true), (b, false), (e, false)]
  | .rmemToBus _ _ m => #[(m, true)]

/-- Slots read by something OTHER than a binding: the outputs, the flop update
fields and the memory next-images (a commit table's images included).

Missing these is the subtle half of the analysis.  A value whose only consumer is
an output is read by no later binding at all, so a last-use computed from binding
operands alone would call it dead at the step that produced it and drop the fact
the final rewrite needs. -/
def terminalRefs (R : ResidualProgram) : Array (ResidualRef × Bool) :=
  (R.outputs.map (fun o => (o.slot, false)))
    ++ (R.flopUpdates.flatMap (fun f =>
          #[(f.din, false)]
            ++ (match f.enable with | some e => #[(e, false)] | none => #[])
            ++ (match f.resetPin with | some r => #[(r, false)] | none => #[])))
    ++ (R.memoryUpdates.flatMap (fun m =>
          #[(m.nextImg, true)] ++ m.commits.map (fun c => (c.nextImg, true))
            ++ (match m.asyncImg with | some a => #[(a, true)] | none => #[])))

/-- `liveAfter R` at index `k` lists the PRODUCED slots that must still be
readable once step `k` has run: those a later binding reads, plus those any
terminal consumer reads.  Source slots are absent on purpose -- they travel as
one universal source-agreement fact, not one per slot. -/
def liveAfter (R : ResidualProgram) : Array (Array (ResidualRef × Bool)) :=
  let nsrc := R.sources.size
  let n := R.bindings.size
  Array.ofFn (n := n) fun k =>
    let laterBindings : Array (ResidualRef × Bool) :=
      (Array.ofFn (n := n) (fun j => j.val)).foldl (fun acc j =>
        if j > k.val then acc ++ exprRefsTyped (R.bindings[j]!).rhs else acc) #[]
    let all := laterBindings ++ terminalRefs R
    -- produced slots only, still in range, de-duplicated
    (all.filter (fun p => p.1 ≥ nsrc ∧ p.1 < nsrc + k.val + 1)).toList.eraseDups.toArray


private def qNat (n : Nat) : Term := quote n

private def qRefs (rs : Array ResidualRef) : MetaM Term := do
  let xs : Array Term := rs.map fun r => (qNat r : Term)
  `(#[$xs,*])

private def qValueType : ValueType → MetaM Term
  | .bv w       => do `(Compiler.ValueType.bv $(qNat w))
  | .mem aw dw  => do `(Compiler.ValueType.mem $(qNat aw) $(qNat dw))

/-- The residual expression as its own CONSTRUCTOR syntax -- the dual of
`ReifyGen.rhsSyntax`, which builds the value-level application instead.  Total
over the datatype: a missing case is a compile error here, not a silent gap. -/
def qExpr : ResidualExpr → MetaM Term
  | .rsum w n a     => do `(Compiler.ResidualExpr.rsum $(qNat w) $(qNat n) $(← qRefs a))
  | .rmult w a      => do `(Compiler.ResidualExpr.rmult $(qNat w) $(← qRefs a))
  | .rand w a       => do `(Compiler.ResidualExpr.rand $(qNat w) $(← qRefs a))
  | .rorBits w a    => do `(Compiler.ResidualExpr.rorBits $(qNat w) $(← qRefs a))
  | .rxor w a       => do `(Compiler.ResidualExpr.rxor $(qNat w) $(← qRefs a))
  | .rredOr w a     => do `(Compiler.ResidualExpr.rredOr $(qNat w) $(← qRefs a))
  | .req w a        => do `(Compiler.ResidualExpr.req $(qNat w) $(← qRefs a))
  | .rshl w a       => do `(Compiler.ResidualExpr.rshl $(qNat w) $(← qRefs a))
  | .rmuxN w a      => do `(Compiler.ResidualExpr.rmuxN $(qNat w) $(← qRefs a))
  | .rnot w a       => do `(Compiler.ResidualExpr.rnot $(qNat w) $(qNat a))
  | .rult w a b     => do `(Compiler.ResidualExpr.rult $(qNat w) $(qNat a) $(qNat b))
  | .rugt w a b     => do `(Compiler.ResidualExpr.rugt $(qNat w) $(qNat a) $(qNat b))
  | .rslt w a b     => do `(Compiler.ResidualExpr.rslt $(qNat w) $(qNat a) $(qNat b))
  | .rsgt w a b     => do `(Compiler.ResidualExpr.rsgt $(qNat w) $(qNat a) $(qNat b))
  | .rsra w a b     => do `(Compiler.ResidualExpr.rsra $(qNat w) $(qNat a) $(qNat b))
  | .rsext w a m    => do `(Compiler.ResidualExpr.rsext $(qNat w) $(qNat a) $(qNat m))
  | .rgetMask w a m => do `(Compiler.ResidualExpr.rgetMask $(qNat w) $(qNat a) $(qNat m))
  | .rudiv w a b    => do `(Compiler.ResidualExpr.rudiv $(qNat w) $(qNat a) $(qNat b))
  | .rsdiv w a b    => do `(Compiler.ResidualExpr.rsdiv $(qNat w) $(qNat a) $(qNat b))
  | .rsetMask w a m v => do
      `(Compiler.ResidualExpr.rsetMask $(qNat w) $(qNat a) $(qNat m) $(qNat v))
  | .rmux w s f t   => do
      `(Compiler.ResidualExpr.rmux $(qNat w) $(qNat s) $(qNat f) $(qNat t))
  | .rmemRead w m a e => do
      `(Compiler.ResidualExpr.rmemRead $(qNat w) $(qNat m) $(qNat a) $(qNat e))
  | .rmemWrite m a d e => do
      `(Compiler.ResidualExpr.rmemWrite $(qNat m) $(qNat a) $(qNat d) $(qNat e))
  | .rmemWriteBE w bw m a d be => do
      `(Compiler.ResidualExpr.rmemWriteBE $(qNat w) $(qNat bw) $(qNat m) $(qNat a)
         $(qNat d) $(qNat be))
  | .rmemLoad w n m b e => do
      `(Compiler.ResidualExpr.rmemLoad $(qNat w) $(qNat n) $(qNat m) $(qNat b) $(qNat e))
  | .rmemToBus w n m => do
      `(Compiler.ResidualExpr.rmemToBus $(qNat w) $(qNat n) $(qNat m))

private def qBinding (b : ResidualBinding) : MetaM Term := do
  `({ ty := $(← qValueType b.ty), rhs := $(← qExpr b.rhs) })

private def qBindings (bs : Array ResidualBinding) : MetaM Term := do
  let xs ← bs.mapM qBinding
  `(#[$xs,*])

/-- The same bindings as a LIST literal.  `runBindings` walks a list, and
`runBindings_step` matches a `cons`; stating the walk over `#[...].toList` leaves
an `Array.toList` the rewrite cannot see through. -/
def qBindingsList (bs : Array ResidualBinding) : MetaM Term := do
  let xs ← bs.mapM qBinding
  `([$xs,*])

end ReifyProof

open ReifyProof

/-- Right-nested conjunction.  `obtain ⟨a, b, c⟩` and the anonymous constructor
both nest RIGHT, so a left fold here would destructure correctly only for a
single conjunct. -/
partial def mkConjR (ts : List Term) : TermElabM Term :=
  match ts with
  | []      => `(True)
  | [x]     => pure x
  | x :: xs => do `($x ∧ $(← mkConjR xs))


/-- Refuse to claim success for a theorem that did not close.

Both emitters used to `logInfo "... proved"` unconditionally, because
`elabCommand` reports a failed proof as an error and carries on rather than
throwing. On a flop design `prove_reified` therefore announced "proved" for a
theorem resting on `sorryAx`. The gate downstream caught it -- so nothing was
ever credited -- but the log said the opposite of the truth, and a log that
lies about the one thing it reports is worse than no log.

The axioms come from the axiom gate's own walk (`Projection.AxiomGate.walkAxioms`), as for
`audit_axioms` and `d3_proof_gate` below, not from Lean's `collectAxioms`, whose stored axiom
sets of imported declarations can miss an axiom (`Projection/AxiomGate.lean`'s header says
when). -/
def auditOrThrow (what : Name) (where_ : String) : CommandElabM Unit := do
  let cs ← liftCoreM (Projection.AxiomGate.walkAxioms what)
  let bad := cs.filter fun a => !(d3AllowedAxioms.contains a)
  if !bad.isEmpty then
    throwError "{where_}: the generated `{what}` depends on DISALLOWED axiom(s) \
      {bad.toList}; allowed: {d3AllowedAxioms}. The theorem did not close -- \
      refusing to report success."

/-- Resizing twice to the same width does not change the resized value. -/
theorem bv_resize_idempotent (w : Nat) (x : BV) :
    bv_resize w (bv_resize w x) = bv_resize w x := by
  simp [bv_resize, mk_bv, bv_uint]

/-- The legacy emitter resizes din before calling the clock-aware helper. -/
theorem flopNextV_resize_din (w : Nat) (din : BV) (en rst : Option BV)
    (rv : Int) (ral : Bool) (old : Option BV) (edge asyncReset : Bool) :
    flopNextV w (bv_resize w din) en rst rv ral old edge asyncReset =
      flopNextV w din en rst rv ral old edge asyncReset := by
  simp only [flopNextV, bv_resize_idempotent]

/-- `denoteResidual` is `stepOfEnv` on the environment the binding walk ends in. -/
theorem denoteResidual_eq_stepOfEnv_run (R : ResidualProgram) (e : ClockEdges) (i : RuntimeInput)
    (s : RuntimeState) :
    denoteResidual R e i s
      = ResidualInc.stepOfEnv R (runBindings R.bindings.toList (sourceEnvArr R.sources i s)) e s :=
  rfl

/-- `stepOfEnv` reads a program's outputs, flop updates and memory updates and nothing else. -/
theorem stepOfEnv_congr {R R' : ResidualProgram} (ho : R.outputs = R'.outputs)
    (hf : R.flopUpdates = R'.flopUpdates) (hm : R.memoryUpdates = R'.memoryUpdates)
    (env : SlotEnv) (e : ClockEdges) (s : RuntimeState) :
    ResidualInc.stepOfEnv R env e s = ResidualInc.stepOfEnv R' env e s := by
  simp only [ResidualInc.stepOfEnv, ho, hf, hm]

/-- `prove_reified <designCert> as <reifiedDef>` -/
syntax (name := proveReified) "prove_reified " ident " as " ident : command

@[command_elab proveReified]
def elabProveReified : CommandElab := fun stx => do
  match stx with
  | `(command| prove_reified $d:ident as $f:ident) => do
    let R ← liftTermElabM do
      let dExpr ← Term.elabTerm d none
      let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
      match compileDesign cert with
      | .error _ => throwError "prove_reified: compileDesign refused {d}"
      | .ok R    => pure R
    let bindsLit ← liftTermElabM (qBindings R.bindings)
    -- A memory WITH a commit table (decision #9) is rewritten to `memPick`, the
    -- form the generated model has; without one, `memNext` unfolds as before.
    let hasTable := R.memoryUpdates.any (fun m => !m.commits.isEmpty)
    let memA := mkIdent (if hasTable then ``Compiler.memNext_eq_memPick else ``Compiler.memNext)
    let memB := mkIdent (if hasTable then ``Compiler.memNext_of_isEmpty else ``Compiler.memNext)
    let nm  := f.getId
    let rNm       := mkIdent (nm ++ `R)
    let okNm      := mkIdent (nm ++ `compilesOk)
    let hRNm      := mkIdent (nm ++ `hR)
    let srcNm     := mkIdent (nm ++ `R_sources)
    let outNm     := mkIdent (nm ++ `R_outputs)
    let flopNm    := mkIdent (nm ++ `R_flops)
    let memNm     := mkIdent (nm ++ `R_mems)
    let bindNm    := mkIdent (nm ++ `R_bindings)
    let eqNm      := mkIdent (nm ++ `eq_compileAndRun)
    let corNm     := mkIdent (nm ++ `correct)
    elabCommand (← `(command|
      def $rNm : Compiler.ResidualProgram :=
        match Compiler.Seq.compileDesignL $d with
        | .ok R => R
        | .error _ => default))
    -- `rfl`, NOT `native_decide`: see the module header.  This is what keeps
    -- `ofReduceBool` out of every theorem below.
    elabCommand (← `(command|
      theorem $okNm : Compiler.compilesOk $d = true := by
        -- two SEQUENTIAL walks of the node list, kernel only: the index-based
        -- `compilesOk` is O(N^2) in the kernel (`Seq.compilesOk_eq_okL`)
        rw [Compiler.Seq.compilesOk_eq_okL]; decide +kernel))
    elabCommand (← `(command|
      theorem $hRNm : Compiler.compileDesign $d = .ok $rNm :=
        Compiler.Seq.compileDesignL_ok_witness $d ((Compiler.Seq.compilesOk_eq_okL $d).symm.trans $okNm)))
    -- Projections only.  Evaluating the maps is left to `simp`, which can do it
    -- on a literal array; the kernel cannot, because `Array.map` is well-founded.
    elabCommand (← `(command|
      theorem $srcNm : ($rNm).sources = ($d).sources := rfl))
    elabCommand (← `(command|
      theorem $outNm : ($rNm).outputs = ($d).outputs.map Compiler.compileOutput := rfl))
    elabCommand (← `(command|
      theorem $flopNm : ($rNm).flopUpdates = ($d).flops.map Compiler.compileFlop := rfl))
    elabCommand (← `(command|
      theorem $memNm : ($rNm).memoryUpdates = ($d).memories.map Compiler.compileMemory := rfl))
    -- The one literal the metaprogram must write out, checked by `rfl` against
    -- the compiler's actual output: a wrong literal fails the build.
    elabCommand (← `(command|
      theorem $bindNm : ($rNm).bindings = $bindsLit := rfl))
    elabCommand (← `(command|
      -- THE GENERATED THEOREM QUANTIFIES THE EDGE VECTOR TOO.
      --
      -- D3 emitted `∀ i st, F i st = compileAndRun D i st`, which no longer
      -- typechecks: the model and the compiler both take an explicit
      -- `ClockEdges`. Quantifying `e` keeps the statement GENERIC -- it is not
      -- specialised to `allEdges D`, so the per-design proof says what it said
      -- before about every schedule rather than only the all-firing one.
      theorem $eqNm : ∀ e i st, $f e i st = Compiler.compileAndRun $d e i st := by
        intro e i st
        simp only [Compiler.compileAndRun, $hRNm:ident, Compiler.denoteResidual,
                   $srcNm:ident, $outNm:ident, $flopNm:ident, $memNm:ident, $bindNm:ident]
        -- AN EXPLICIT, FINITE BUDGET.  `simp`'s default is
        -- `defaultMaxSteps := 100000` (Lean 4.31 `Init/MetaTypes.lean:208`) and
        -- nothing here ever raised it, so every design past roughly a hundred
        -- bindings died on the step limit and reported as if the theorem had
        -- refused to close.  `maxHeartbeats 0` in the probe already removes the
        -- TIME budget; this is the same kind of bound and the same reason.
        --
        -- Finite on purpose.  An unbounded search turns a design that will
        -- never close into a job that never ends, and the sweep would have to
        -- tell those apart by wall clock. A budget that is exceeded is an
        -- UNDECIDED outcome -- the sweep records it as a resource stop, not as
        -- a refusal -- so raising it later costs nothing but time and retracts
        -- no result.
        simp (maxSteps := 4000000)
             [$f:ident, $d:ident, Compiler.runBindings, Compiler.denoteExpr,
              Compiler.refBV, Compiler.refBVs, Compiler.refMem, Compiler.denoteRef,
              Compiler.sourceEnvArr, Compiler.compileOutput, Compiler.compileFlop,
              Compiler.compileMemory, $memA:ident, $memB:ident, Compiler.memHeld, Compiler.flopNext_eq,
              Compiler.flopNextV_resize_din, CertVal.asBV, CertVal.asMem]))
    elabCommand (← `(command|
      theorem $corNm : ∀ e i st, $f e i st = Compiler.interpretDesign $d e i st := by
        intro e i st
        rw [$eqNm:ident e i st]
        exact Compiler.compileAndRun_correct $d $okNm e i st))
    auditOrThrow (nm ++ `correct) "prove_reified"
    logInfo m!"prove_reified: {corNm} proved, {R.bindings.size} bindings"
  | _ => throwUnsupportedSyntax

/-- `compile_chunk_fact <designCert> from <lo> take <len> as <name>` — one
chunk-local fact about the COMPILER, with the accumulator left abstract:

    <name> (acc) : compileFrom <D> <lo> <len> acc = .ok (acc.push b_lo ... )

Nothing in the statement mentions the design beyond this chunk's own bindings,
and `acc` is universally quantified, so the whole residual is never named. With
`Compiler.compileFrom_add` these compose into `compileGraph D = .ok ...` with no
step evaluating the compiler over the whole design.

Emitted on its own so the per-chunk cost can be MEASURED before it is wired
into the prover: `compileFrom` still resolves `D.nodes[start]?` against the
design's full node literal, and whether that normalises the source array once
per chunk is the question this command exists to answer. -/
syntax (name := compileChunkFact) "compile_chunk_fact " ident
  " from " num " take " num " as " ident : command

@[command_elab compileChunkFact]
def elabCompileChunkFact : CommandElab := fun stx => do
  match stx with
  | `(command| compile_chunk_fact $d:ident from $lo:num take $len:num as $nm:ident) => do
    let (cert, R) ← liftTermElabM do
      let dExpr ← Term.elabTerm d none
      let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
      match compileDesign cert with
      | .error _ => throwError "compile_chunk_fact: compileDesign refused {d}"
      | .ok R    => pure (cert, R)
    let lo' := lo.getNat
    let len' := len.getNat
    if lo' + len' > R.bindings.size then
      throwError "compile_chunk_fact: [{lo'}, {lo'+len'}) is outside the \
        design's {R.bindings.size} binding(s)"
    let accId := mkIdent (Name.mkSimple "acc")
    let mut rhs : Term ← `($accId:ident)
    for k in [lo' : lo' + len'] do
      let b := R.bindings[k]!
      let tyQ ← liftTermElabM (match b.ty with
        | .bv w     => `(Compiler.ValueType.bv $(quote w))
        | .mem a w  => `(Compiler.ValueType.mem $(quote a) $(quote w)))
      let rhsQ ← liftTermElabM (ReifyProof.qExpr b.rhs)
      rhs ← `(($rhs).push { ty := $tyQ, rhs := $rhsQ })
    -- One CLOSED lookup per node, by `rfl`. Measured, kernel array indexing is
    -- flat in the index -- +13 MB at node 0 and +25 MB at node 1152 of a
    -- 1,186-node design -- whereas letting `simp` reach the node by unfolding
    -- the design costs +120 MB at the front and +2.10 GB at the back, and
    -- exceeds the default step limit outright past the middle.
    --
    -- So the design is NOT in the chunk's simp set: these facts are, and simp
    -- never walks the node array.
    let lkNm : Nat → Ident := fun k =>
      mkIdent (nm.getId ++ Name.mkSimple s!"look{k}")
    for k in [lo' : lo' + len'] do
      match cert.nodes[k]? with
      | none => throwError "compile_chunk_fact: no node {k}"
      | some c =>
        -- `DenseNodeCert` derives `Repr`, so the literal round-trips through
        -- the parser; a hand-written quoter would need a case per LGraphOp
        -- constructor and would silently go stale when one is added.
        let str := toString (repr c)
        let cq : Term ←
          match Lean.Parser.runParserCategory (← getEnv) `term str with
          | .ok stx   => pure ⟨stx⟩
          | .error e  => throwError "compile_chunk_fact: could not re-parse \
              node {k} from its Repr: {e}"
        elabCommand (← `(command|
          theorem $(lkNm k) : ($d).nodes[$(quote k)]? = some $cq := rfl))
    let mut lks : Array (TSyntax `Lean.Parser.Tactic.simpLemma) := #[]
    for k in [lo' : lo' + len'] do
      lks := lks.push (← `(Lean.Parser.Tactic.simpLemma| $(lkNm k):ident))
    elabCommand (← `(command|
      theorem $nm ($accId : Array Compiler.ResidualBinding) :
          Compiler.compileFrom $d $(quote lo') $(quote len') $accId = .ok $rhs := by
        simp [Compiler.compileFrom, Compiler.compileOp, Compiler.opValueType,
              Compiler.DesignCert.slotOfNode, $lks,*]))
    logInfo m!"compile_chunk_fact: {nm} over [{lo'}, {lo' + len'})"
  | _ => throwUnsupportedSyntax

/-- Emit the four declarations that depend ONLY on the certificate:
`<base>.R`, `<base>.compilesOk`, `<base>.hR`, `<base>.parts`.

Split out so the same four can be emitted into a module instead, which is what
`prove_design_facts` does and what `design_facts_imported` then consumes. They
are grouped because they are exactly the declarations a composition could
obtain from elsewhere: none mentions the model.

`<base>.compilesOk` is the one that matters for cost. `compilesOk D` is
`match compileDesign D with | .ok _ => true | _ => false`, so proving it by
`rfl` obliges the KERNEL to run the compiler over the whole design --
elaboration does not, because the elaborator uses the evaluator. -/
def emitDesignFacts (d : Ident) (base : Name) : CommandElabM Unit := do
  let rNm   := mkIdent (base ++ `R)
  let okNm  := mkIdent (base ++ `compilesOk)
  let hRNm  := mkIdent (base ++ `hR)
  let partsNm := mkIdent (base ++ `parts)
  elabCommand (← `(command|
    def $rNm : Compiler.ResidualProgram :=
      match Compiler.Seq.compileDesignL $d with | .ok R => R | .error _ => default))
  elabCommand (← `(command| theorem $okNm : Compiler.compilesOk $d = true := by
        -- two SEQUENTIAL walks of the node list, kernel only: the index-based
        -- `compilesOk` is O(N^2) in the kernel (`Seq.compilesOk_eq_okL`)
        rw [Compiler.Seq.compilesOk_eq_okL]; decide +kernel))
  elabCommand (← `(command|
    theorem $hRNm : Compiler.compileDesign $d = .ok $rNm :=
      Compiler.Seq.compileDesignL_ok_witness $d ((Compiler.Seq.compilesOk_eq_okL $d).symm.trans $okNm)))
  -- The four projections come from the GENERIC `compileDesign_parts`,
  -- instantiated at `hR`, rather than from four `rfl`s. Each `rfl` made the
  -- KERNEL evaluate `compileDesign D` and force the whole residual, once per
  -- projection -- measured as the single largest step of the proof, and where
  -- the 1,186-binding proof was killed. Instantiating a theorem proved once
  -- for an arbitrary design computes nothing.
  elabCommand (← `(command|
    theorem $partsNm :
        Compiler.DesignCert.DepsBounded $d
        ∧ Compiler.compileGraph $d = .ok ($rNm).bindings
        ∧ ($rNm).sources = ($d).sources
        ∧ ($rNm).outputs = ($d).outputs.map Compiler.compileOutput
        ∧ ($rNm).flopUpdates = ($d).flops.map Compiler.compileFlop
        ∧ ($rNm).memoryUpdates = ($d).memories.map Compiler.compileMemory :=
      Compiler.compileDesign_parts $d $rNm $hRNm))

/-- `prove_design_facts <cert> as <name>` — emit the certificate-only facts
into whatever module this appears in, for a composition to import.

MEASUREMENT instrument for DESIGN_FACTS_MEASUREMENT.md, not a production path.
Same four declarations, same names, same proofs as `prove_reified_chunked`
emits inline; only the module they are kernel-checked in differs. -/
syntax (name := proveDesignFacts) "prove_design_facts " ident " as " ident : command

@[command_elab proveDesignFacts]
def elabProveDesignFacts : CommandElab := fun stx => do
  match stx with
  | `(command| prove_design_facts $d:ident as $f:ident) => do
    emitDesignFacts d f.getId
    logInfo m!"prove_design_facts: {f}.R/.compilesOk/.hR/.parts emitted"
  | _ => throwUnsupportedSyntax

/-- `prove_reified_chunked … opt [tables]`: the model `reify_design_chunked … opt [tables]`
emitted from the optimized program's literals (`emitProgLiterals`) is `interpretDesign`. The
program is `applyCert R c`: `R` the compiled program, `c` the optimizer's certificate, which the
checker accepted.

    <F>.R, .compilesOk, .hR, .parts   compileDesign D = .ok <F>.R        (as without `opt`)
    <F>.cert                          the certificate, a literal
    <F>.seg{j}, <F>.chunk{j}_eq       chunk_j e = runBindings seg_j e      (as without `opt`;
                                      runBindingsF, on tables)
    <F>.Ropt                          the program: the model's literals (sources and roots) and
                                      the segments' bindings
    <F>.valid    validate <F>.R <F>.cert = true                            (decide +kernel)
    <F>.applied  applyCert <F>.R <F>.cert = <F>.Ropt                       (decide +kernel)
    <F>.env_eq   the chunks, composed, are the binding walk of <F>.Ropt
    <F>.eq_denote  F e i st = denoteResidual <F>.Ropt e i st   (denoteResidualF, on tables)
    <F>.correct    F e i st = interpretDesign D e i st
                   (on tables: absRes (F e i st) = interpretDesign D e i (absS st),
                    through ResidualFlat.denoteResidualF_abs)
                   (eq_denote, applied, validate_sound valid, compileDesign_correct hR)

The model side is the chunked one: no goal grows with the design. The checker and the rebuild
are evaluated by the kernel over the whole program, whose arrays the kernel walks as lists, and
that does not scale: measured, SoomRV CacheWriteInterface (90 nodes) proves in 25 s; on IntALU
(416 nodes) the kernel's evaluation of `valid` alone passes 8 GB. -/
def proveChunkedProg (d f : Ident) (csize : Nat) (R : ResidualProgram)
    (c : ResidualOpt.OptCert) (tables : Bool) : CommandElabM Unit := do
  let R' := ResidualOpt.applyCert R c
  let what := s!"prove_reified_chunked … opt{if tables then " … tables" else ""}"
  let base  := f.getId
  let nb    := R'.bindings.size
  let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
  let bnd   : Nat → Nat := fun j => min (j * csize) nb
  let iId   := mkIdent (Name.mkSimple "i")
  let stId  := mkIdent (Name.mkSimple "st")
  let eId   := mkIdent (Name.mkSimple "e")
  let segNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"seg{j}")
  let chkNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}")
  let eqNmJ : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}_eq")
  let env ← getEnv
  for nm in [base, base ++ `srcs, base ++ `roots, base ++ Name.mkSimple "chunk0"] do
    if !(env.contains nm) then
      throwError "{what}: `{nm}` is not in scope. This command proves the model \
        `reify_design_chunked {d} as {f}` emits with the same clauses."
  markPhase "prover_start"
  emitDesignFacts d base
  markPhase "compiles_ok"
  let rNm    := mkIdent (base ++ `R)
  let hRNm   := mkIdent (base ++ `hR)
  let certNm := mkIdent (base ++ `cert)
  let roptNm := mkIdent (base ++ `Ropt)
  -- the segments of the program and the per-chunk obligations
  for j in [0 : nseg] do
    let lit ← liftTermElabM (ReifyProof.qBindingsList (R'.bindings.extract (bnd j) (bnd (j+1))))
    elabCommand (← `(command| def $(segNm j) : List Compiler.ResidualBinding := $lit))
    if tables then
      elabCommand (← `(command|
        theorem $(eqNmJ j) ($eId : Compiler.ResidualFlat.SlotEnvF) :
            $(chkNm j) $eId = Compiler.ResidualFlat.runBindingsF $(segNm j) $eId := by
          -- `delta`, not `simp only [chunk_j]`: see the unoptimized path below
          delta $(chkNm j):ident
          simp only [$(segNm j):ident, Compiler.ResidualFlat.runBindingsF,
                     Compiler.ResidualFlat.denoteExprF, Compiler.ResidualFlat.refBVsF,
                     Compiler.ResidualFlat.tvBV, Compiler.ResidualFlat.tvMem,
                     Compiler.ResidualFlat.rmemReadF, Compiler.ResidualFlat.rmemWriteF,
                     Compiler.ResidualFlat.rmemWriteBEF, Compiler.ResidualFlat.rmemLoadF,
                     Compiler.ResidualFlat.rmemToBusF, List.map_cons, List.map_nil]
          -- simp does not rewrite inside the `Decidable` instance of an `if` whose condition
          -- reads a table operator's result: the two sides then differ only in the instance
          -- (a table operator unfolded or not), which `rfl` unfolds
          all_goals rfl))
    else
      elabCommand (← `(command|
        theorem $(eqNmJ j) ($eId : Compiler.SlotEnv) :
            $(chkNm j) $eId = Compiler.runBindings $(segNm j) $eId := by
          -- `delta`, not `simp only [chunk_j]`: see the unoptimized path below
          delta $(chkNm j):ident
          simp only [$(segNm j):ident, Compiler.runBindings,
                     Compiler.denoteExpr, Compiler.refBVs,
                     List.map_cons, List.map_nil]))
    markPhase s!"chunk_eq {j}"
  let appTerm ← liftTermElabM do
    let rec go (j : Nat) : TermElabM Term :=
      if j + 1 ≥ nseg then `($(segNm j))
      else do `($(segNm j) ++ $(← go (j+1)))
    go 0
  let srcsId  := mkIdent (base ++ `srcs)
  let outsId  := mkIdent (base ++ `outs)
  let flopsId := mkIdent (base ++ `flops)
  let memsId  := mkIdent (base ++ `mems)
  let rootsId := mkIdent (base ++ `roots)
  elabCommand (← `(command|
    def $roptNm : Compiler.ResidualProgram :=
      { sources := $srcsId, bindings := ($appTerm).toArray, outputs := $outsId,
        flopUpdates := $flopsId, memoryUpdates := $memsId }))
  -- the program is denoteResidual-equal to the compiled one, through the proved checker, which
  -- accepts the certificate, and the fixed rebuild
  let validNm := mkIdent (base ++ `valid)
  let applNm  := mkIdent (base ++ `applied)
  addLiteralDef certNm.getId (mkConst ``ResidualOpt.OptCert) (toExpr c)
  elabCommand (← `(command|
    theorem $validNm : Compiler.ResidualOpt.validate $rNm $certNm = true := by decide +kernel))
  markPhase "valid"
  elabCommand (← `(command|
    theorem $applNm : Compiler.ResidualOpt.applyCert $rNm $certNm = $roptNm := by decide +kernel))
  markPhase "applied"
  -- the chunks, composed, are the binding walk of the program
  let segsEq := mkIdent (base ++ `segs_eq)
  elabCommand (← `(command|
    theorem $segsEq : ($roptNm).bindings.toList = $appTerm := rfl))
  let srcEnv ← liftTermElabM (if tables then `(Compiler.ResidualFlat.sourceEnvF $srcsId $iId $stId)
                              else `(Compiler.sourceEnvArr $srcsId $iId $stId))
  let mut comp := srcEnv
  for j in [0 : nseg] do
    comp ← liftTermElabM `($(chkNm j) $comp)
  let mut rules : Array (TSyntax `Lean.Parser.Tactic.rwRule) :=
    #[← `(Lean.Parser.Tactic.rwRule| $segsEq:ident)]
  for _ in [0 : nseg - 1] do
    rules := rules.push (← if tables then `(Lean.Parser.Tactic.rwRule| Compiler.ResidualFlat.runBindingsF_append)
                           else `(Lean.Parser.Tactic.rwRule| Compiler.runBindings_append))
  for j in [0 : nseg] do
    rules := rules.push (← `(Lean.Parser.Tactic.rwRule| $(eqNmJ j):ident))
  let envEq := mkIdent (base ++ `env_eq)
  if tables then
    elabCommand (← `(command|
      theorem $envEq ($iId : Compiler.RuntimeInput) ($stId : Compiler.ResidualFlat.RuntimeStateF) :
          $comp = Compiler.ResidualFlat.runBindingsF (($roptNm).bindings.toList) $srcEnv := by
        rw [$rules,*]))
  else
    elabCommand (← `(command|
      theorem $envEq ($iId : Compiler.RuntimeInput) ($stId : Compiler.RuntimeState) :
          $comp = Compiler.runBindings (($roptNm).bindings.toList) $srcEnv := by
        rw [$rules,*]))
  markPhase "env_eq"
  -- the model is the program's step: its roots are the program's (`stepOfEnv_congr`)
  let eqdNm := mkIdent (base ++ `eq_denote)
  if tables then
    elabCommand (← `(command|
      theorem $eqdNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.ResidualFlat.RuntimeStateF),
          $f $eId $iId $stId = Compiler.ResidualFlat.denoteResidualF $roptNm $eId $iId $stId := by
        intro $eId:ident $iId:ident $stId:ident
        rw [Compiler.ResidualFlat.denoteResidualF,
          Compiler.ResidualFlat.stepOfEnvF_congr (R := $roptNm) (R' := $rootsId) rfl rfl rfl,
          show ($roptNm).sources = $srcsId from rfl, ← $envEq:ident $iId $stId]
        rfl))
  else
    elabCommand (← `(command|
      theorem $eqdNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState),
          $f $eId $iId $stId = Compiler.denoteResidual $roptNm $eId $iId $stId := by
        intro $eId:ident $iId:ident $stId:ident
        rw [Compiler.denoteResidual_eq_stepOfEnv_run,
          Compiler.stepOfEnv_congr (R := $roptNm) (R' := $rootsId) rfl rfl rfl,
          show ($roptNm).sources = $srcsId from rfl, ← $envEq:ident $iId $stId]
        rfl))
  markPhase "eq_denote"
  -- the program's step is interpretDesign's
  let semNm := mkIdent (base ++ `Ropt_correct)
  elabCommand (← `(command|
    theorem $semNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
        ($stId : Compiler.RuntimeState),
        Compiler.denoteResidual $roptNm $eId $iId $stId = Compiler.interpretDesign $d $eId $iId $stId := by
      intro $eId:ident $iId:ident $stId:ident
      rw [← $applNm:ident, Compiler.ResidualOpt.validate_sound $validNm $eId $iId $stId]
      exact Compiler.compileDesign_correct $d $rNm $hRNm $eId $iId $stId))
  let corNm := mkIdent (base ++ `correct)
  if tables then
    elabCommand (← `(command|
      theorem $corNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.ResidualFlat.RuntimeStateF),
          Compiler.ResidualFlat.absRes ($f $eId $iId $stId)
            = Compiler.interpretDesign $d $eId $iId (Compiler.ResidualFlat.absS $stId) := by
        intro $eId:ident $iId:ident $stId:ident
        rw [$eqdNm:ident $eId $iId $stId, Compiler.ResidualFlat.denoteResidualF_abs]
        exact $semNm:ident $eId $iId (Compiler.ResidualFlat.absS $stId)))
  else
    elabCommand (← `(command|
      theorem $corNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState),
          $f $eId $iId $stId = Compiler.interpretDesign $d $eId $iId $stId := by
        intro $eId:ident $iId:ident $stId:ident
        rw [$eqdNm:ident $eId $iId $stId]
        exact $semNm:ident $eId $iId $stId))
  markPhase "correct"
  markPhase "audit_start"
  auditOrThrow (base ++ `correct) what
  markPhase "audit_done"
  logInfo m!"{what}: {corNm} proved over the optimized program's {nb} binding(s) \
    ({R.bindings.size} compiled) in {nseg} chunk(s) of at most {csize}"

/-- `prove_reified_chunked <designCert> as <name> [size <n>]` — proves the model
`reify_design_chunked` emitted, with the SAME `size`.

Each chunk carries its own obligation, for an ARBITRARY environment:

    <F>.chunk_j_eq (e) : <F>.chunk_j e = runBindings <F>.seg_j e

so no single goal grows with the design -- that is the whole point of chunking
rather than one let-chain. They compose through `Compiler.runBindings_append`
into one environment equality, and the roots are then read from that
environment exactly as `denoteResidual` reads them, which is why the closing
step needs no per-slot facts at all.

Emits `<F>.correct : <F> = interpretDesign <D>` and audits its axioms. -/
syntax (name := proveReifiedChunked) "prove_reified_chunked " ident " as " ident
  (" size " num)? (&" opt")? (&" tables")? (" using " ident)? (" facts_imported ")?
  (" design_facts_imported ")? : command

@[command_elab proveReifiedChunked]
def elabProveReifiedChunked : CommandElab := fun stx => do
  match stx with
  | `(command| prove_reified_chunked $d:ident as $f:ident $[size $sz]? $[opt%$o]? $[tables%$tb]? $[using $ns]?
        $[facts_imported%$fi]? $[design_facts_imported%$dfi]?) => do
    let factsImported := fi.isSome
    let designFactsImported := dfi.isSome
    let (cert, R) ← liftTermElabM do
      let dExpr ← Term.elabTerm d none
      let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
      match compileDesign cert with
      | .error _ => throwError "prove_reified_chunked: compileDesign refused {d}"
      | .ok R    => pure (cert, R)
    if o.isSome || tb.isSome then
      if ns.isSome || factsImported || designFactsImported then
        throwError "prove_reified_chunked … opt/tables: `using`, `facts_imported` and \
          `design_facts_imported` are for the module backend, which proves the \
          unoptimized model with memories as functions only"
      let c := ResidualOpt.optimizeRaw R
      if o.isSome && ResidualOpt.validate R c then
        proveChunkedProg d f (match sz with | some k => max 1 k.getNat | none => 32) R c tb.isSome
        return
      -- no `opt`, or the checker refused: `reify_design_chunked` emitted the unoptimized model
      -- (with `tables`, on tables), which the path below proves
    let tables := tb.isSome
    markPhase "prover_start"
    -- A memory WITH a commit table (decision #9) is rewritten to `memPick`, the
    -- form the generated model has; without one, `memNext` unfolds as before.
    let hasTable := R.memoryUpdates.any (fun m => !m.commits.isEmpty)
    let memA := mkIdent (if hasTable then ``Compiler.memNext_eq_memPick else ``Compiler.memNext)
    let memB := mkIdent (if hasTable then ``Compiler.memNext_of_isEmpty else ``Compiler.memNext)
    let csize := match sz with | some k => max 1 k.getNat | none => 32
    let nb    := R.bindings.size
    let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
    let base  := f.getId
    let iId   := mkIdent (Name.mkSimple "i")
    let stId  := mkIdent (Name.mkSimple "st")
    let eArg  := mkIdent (Name.mkSimple "e")
    let bnd   : Nat → Nat := fun j => min (j * csize) nb
    let segNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"seg{j}")
    let chkNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}")
    let eqNmJ : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}_eq")
    let env ← getEnv
    if !(env.contains base) then
      throwError "prove_reified_chunked: no model named `{base}` is in scope. \
        This command PROVES a model emitted by `reify_design_chunked {d} as {f}`."
    if !(env.contains (base ++ Name.mkSimple "chunk0")) then
      throwError "prove_reified_chunked: `{base}` is in scope but `{base}.chunk0` \
        is not. That is the signature of a model emitted by a DIFFERENT reifier; \
        a chunk theorem must not be credited for it."
    -- the residual, and the facts the closing step reads off it. These are
    -- bound as NAMES whether or not this command emits them: the closing step
    -- and `eq_compileAndRun` refer to them either way, and under
    -- `design_facts_imported` they resolve to the imported declarations.
    let rNm   := mkIdent (base ++ `R)
    let okNm  := mkIdent (base ++ `compilesOk)
    let hRNm  := mkIdent (base ++ `hR)
    if designFactsImported then
      let env ← getEnv
      for nm in [rNm, mkIdent (base ++ `compilesOk), mkIdent (base ++ `hR),
                 mkIdent (base ++ `parts)] do
        if !(env.contains nm.getId) then
          throwError "prove_reified_chunked … design_facts_imported: \
            `{nm.getId}` is not in scope. Import the module that emits it, or \
            drop the clause to emit it here."
      markPhase "compiles_ok imported"
    else
      emitDesignFacts d base
      markPhase "compiles_ok"
    -- The four projections come from the GENERIC `compileDesign_parts`,
    -- instantiated at `hR`, rather than from four `rfl`s.
    --
    -- Each `rfl` made the KERNEL evaluate `compileDesign D` and force the whole
    -- residual, once per projection. Measured, that was the single largest step
    -- of the proof (`projections` 5.24 s on a 133-binding design where every
    -- chunk theorem together cost 0.20 s) and it is where the 1,186-binding
    -- proof was killed: the markers stop at `compiles_ok`, the step before.
    --
    -- `compileDesign_parts` is proved once, for an arbitrary design, so
    -- instantiating it computes nothing. The statements are unchanged -- the
    -- same four equalities, now derived from the generic theorem instead of by
    -- evaluation -- so this is reuse, not a weakened obligation.
    let partsNm := mkIdent (base ++ `parts)
    -- COVERAGE, asserted rather than argued. The composition does
    -- `show compileFrom D 0 nb #[] = _` against `compileGraph`, which is
    -- `compileFrom D 0 D.nodes.size #[]`, so a wrong `nb` fails to typecheck
    -- -- but that is reasoning about the proof, not a check inside it. This
    -- states it: the chunks tile exactly [0, D.nodes.size), no tail omitted.
    let covNm := mkIdent (base ++ `chunks_cover)
    elabCommand (← `(command|
      theorem $covNm : ($d).nodes.size = $(quote nb) := rfl))
    let sNm := mkIdent (base ++ `R_sources)
    elabCommand (← `(command|
      theorem $sNm : ($rNm).sources = ($d).sources := ($partsNm).2.2.1))
    let oProjNm := mkIdent (base ++ `R_outputs_proj)
    elabCommand (← `(command|
      theorem $oProjNm : ($rNm).outputs = ($d).outputs.map Compiler.compileOutput :=
        ($partsNm).2.2.2.1))
    let fProjNm := mkIdent (base ++ `R_flops_proj)
    elabCommand (← `(command|
      theorem $fProjNm : ($rNm).flopUpdates = ($d).flops.map Compiler.compileFlop :=
        ($partsNm).2.2.2.2.1))
    let mProjNm := mkIdent (base ++ `R_mems_proj)
    elabCommand (← `(command|
      theorem $mProjNm : ($rNm).memoryUpdates = ($d).memories.map Compiler.compileMemory :=
        ($partsNm).2.2.2.2.2))
    markPhase "projections"
    -- 1. the segment lists, and the per-chunk obligations
    --
    -- `facts_imported` means some module already emitted these and this
    -- composition imports them. They are then CHECKED to be in scope rather
    -- than re-emitted: a missing one must be an error here, not a silent
    -- re-proof that would put the cost straight back into this process, which
    -- is the entire point of importing them.
    if factsImported then
      let env ← getEnv
      for j in [0 : nseg] do
        for nm in [segNm j, eqNmJ j] do
          if !(env.contains nm.getId) then
            throwError "prove_reified_chunked … facts_imported: `{nm.getId}` is \
              not in scope. Import the module that emits it, or drop \
              `facts_imported` to emit it here."
      markPhase "chunk_eq imported"
    else
      for j in [0 : nseg] do
        let lit ← liftTermElabM (ReifyProof.qBindingsList (R.bindings.extract (bnd j) (bnd (j+1))))
        elabCommand (← `(command| def $(segNm j) : List Compiler.ResidualBinding := $lit))
        if tables then
          elabCommand (← `(command|
            theorem $(eqNmJ j) ($eArg : Compiler.ResidualFlat.SlotEnvF) :
                $(chkNm j) $eArg = Compiler.ResidualFlat.runBindingsF $(segNm j) $eArg := by
              delta $(chkNm j):ident
              simp only [$(segNm j):ident, Compiler.ResidualFlat.runBindingsF,
                         Compiler.ResidualFlat.denoteExprF, Compiler.ResidualFlat.refBVsF,
                         Compiler.ResidualFlat.tvBV, Compiler.ResidualFlat.tvMem,
                         Compiler.ResidualFlat.rmemReadF, Compiler.ResidualFlat.rmemWriteF,
                         Compiler.ResidualFlat.rmemWriteBEF, Compiler.ResidualFlat.rmemLoadF,
                         Compiler.ResidualFlat.rmemToBusF, List.map_cons, List.map_nil]
              -- see `proveChunkedProg`: the sides may differ in an `if`'s instance only
              all_goals rfl))
          markPhase s!"chunk_eq {j}"
          continue
        elabCommand (← `(command|
          theorem $(eqNmJ j) ($eArg : Compiler.SlotEnv) :
              $(chkNm j) $eArg = Compiler.runBindings $(segNm j) $eArg := by
            -- `delta`, NOT `simp only [chunk_j]`: naming the chunk in `simp`
            -- makes Lean generate `chunk_j.eq_1`; on the pinned Lean 4.36 that runs
            -- `inferDefEqAttr`, a Meta `isDefEq` of the chunk against its own
            -- `have` chain that costs 2x per binding (measured: 22 bindings,
            -- 236 s). `delta` unfolds without an equation lemma.
            delta $(chkNm j):ident
            simp only [$(segNm j):ident, Compiler.runBindings,
                       Compiler.denoteExpr, Compiler.refBVs,
                       List.map_cons, List.map_nil]))
        markPhase s!"chunk_eq {j}"
    -- 2. the flat list IS the segments appended, by one `rfl`
    let segsEq := mkIdent (base ++ `segs_eq)
    let appTerm ← liftTermElabM do
      let rec go (j : Nat) : TermElabM Term :=
        if j + 1 ≥ nseg then `($(segNm j))
        else do `($(segNm j) ++ $(← go (j+1)))
      go 0
    -- THE BRIDGE. `R.bindings` is related to the generated segments through
    -- the COMPILER, chunk by chunk, so no step evaluates `compileDesign` over
    -- the whole design. The previous `R.bindings.toList = <literal> := rfl`
    -- did exactly that and is gone: measured, it alone exceeded the 10 GB
    -- guard on a 1,186-binding design.
    --
    -- Per chunk: one closed `rfl` lookup per node (kernel indexing is flat in
    -- the index; `simp` reaching the node by unfolding the design is not), then
    -- one fact about `compileFrom` over that chunk with the accumulator left
    -- ABSTRACT. `compileFrom_step` chains them. Nothing here names the whole
    -- residual.
    -- With `using NS` the chunk facts are IMPORTED from modules that already
    -- built and checked them; regenerating would re-pay in this process the
    -- kernel checking that the split exists to distribute.
    let cfNm : Nat → Ident := match ns with
      | some n => fun j => mkIdent (n.getId ++ Name.mkSimple s!"cf{j}")
      | none   => fun j => mkIdent (base ++ Name.mkSimple s!"cf{j}")
    for j in (if ns.isSome then [0:0] else [0 : nseg]) do
      let lo' := bnd j
      let hi' := bnd (j+1)
      -- The chunk fact is `rfl` against `compileFrom` directly, so nothing
      -- about the design is quoted here and there is no round-trip to trust.
      -- An earlier revision proved it by `simp` over per-node lookup lemmas;
      -- those lemmas needed the node literals, which came from `Repr`. Both
      -- are gone: `rfl` is both smaller and, measured on txfma_e6, about twice
      -- as fast (13.17 s against 25.41 s at the same memory).
      let accId := mkIdent (Name.mkSimple "acc")
      let mut rhs : Term ← `($accId:ident)
      for k in [lo' : hi'] do
        let b := R.bindings[k]!
        let tyQ ← liftTermElabM (match b.ty with
          | .bv w    => `(Compiler.ValueType.bv $(quote w))
          | .mem a w => `(Compiler.ValueType.mem $(quote a) $(quote w)))
        let rhsQ ← liftTermElabM (ReifyProof.qExpr b.rhs)
        rhs ← `(($rhs).push { ty := $tyQ, rhs := $rhsQ })
      -- Through the SEQUENTIAL walk of the chunk's slice of the node list
      -- (`Seq.compileFrom_eq_slice`), not `compileFrom` directly: that reads
      -- `D.nodes[start]?`, which costs the kernel O(start) per node, so the
      -- chunk facts together cost O(N^2) (picorv32: 364-450 s).
      elabCommand (← `(command|
        theorem $(cfNm j) ($accId : Array Compiler.ResidualBinding) :
            Compiler.compileFrom $d $(quote lo') $(quote (hi' - lo')) $accId
              = .ok $rhs := by
          rw [Compiler.Seq.compileFrom_eq_slice $d $(quote lo') $(quote (hi' - lo')) $accId
                (by rw [$covNm:ident]; all_goals decide)]
          -- `all_goals`: harmless if the `rfl` that `rw` tries already closed it.
          all_goals rfl))
      markPhase s!"compile_chunk {j}"
    -- NAMED PREFIXES. Chaining the chunks directly made `compileGraph_eq`
    -- rewrite 38 times through an ever-growing push chain, so its proof term
    -- carried a copy of the accumulator at every step -- O(N^2) even though
    -- each `cf_j` is `rfl`. Each `pre{j+1}` instead REFERENCES `pre{j}` and
    -- adds only its own chunk, so every definition and every step statement is
    -- O(chunk) and the whole chain is O(N).
    let preNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"pre{j}")
    elabCommand (← `(command|
      def $(preNm 0) : Array Compiler.ResidualBinding := #[]))
    for j in [0 : nseg] do
      let mut body : Term ← `($(preNm j))
      for k in [bnd j : bnd (j+1)] do
        let b := R.bindings[k]!
        let tyQ ← liftTermElabM (match b.ty with
          | .bv w    => `(Compiler.ValueType.bv $(quote w))
          | .mem a w => `(Compiler.ValueType.mem $(quote a) $(quote w)))
        let rhsQ ← liftTermElabM (ReifyProof.qExpr b.rhs)
        body ← `(($body).push { ty := $tyQ, rhs := $rhsQ })
      elabCommand (← `(command|
        def $(preNm (j+1)) : Array Compiler.ResidualBinding := $body))
    markPhase "prefixes"
    -- each step is stated between two NAMES; the abstract-accumulator chunk
    -- fact supplies the proof, and `pre{j+1}` is definitionally its result.
    let stepNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"st{j}")
    for j in [0 : nseg] do
      elabCommand (← `(command|
        theorem $(stepNm j) :
            Compiler.compileFrom $d $(quote (bnd j)) $(quote (bnd (j+1) - bnd j))
              $(preNm j) = .ok $(preNm (j+1)) := $(cfNm j) $(preNm j)))
    markPhase "prefix_steps"
    let mut ctacs : Array (TSyntax `tactic) := #[]
    ctacs := ctacs.push (← `(tactic|
      show Compiler.compileFrom $d 0 $(quote nb) $(preNm 0) = _))
    for j in [0 : nseg] do
      let lo' := bnd j
      let len' := bnd (j+1) - lo'
      let rem  := nb - bnd (j+1)
      ctacs := ctacs.push (← `(tactic|
        rw [show ($(quote (nb - lo')) : Nat) = $(quote len') + $(quote rem) from rfl,
            Compiler.compileFrom_step $(quote lo') $(quote len') $(quote rem)
              $(stepNm j)]))
    ctacs := ctacs.push (← `(tactic| rfl))
    let cgNm := mkIdent (base ++ `compileGraph_eq)
    elabCommand (← `(command|
      theorem $cgNm : Compiler.compileGraph $d = .ok $(preNm nseg) := by $ctacs*))
    markPhase "compileGraph_eq"
    -- and therefore R.bindings IS that chain -- by injection, no evaluation
    let rbNm := mkIdent (base ++ `R_bindings_eq)
    elabCommand (← `(command|
      theorem $rbNm : ($rNm).bindings = $(preNm nseg) := by
        have h := ($partsNm).2.1
        rw [$cgNm:ident] at h
        exact (Except.ok.inj h).symm))
    markPhase "R_bindings_eq"
    -- One step per chunk, by REWRITING (`Array.toList_push`), never by
    -- evaluation: `rfl` on the whole `pre{nseg}.toList` rebuilt every push
    -- chain in the kernel, O(N^2), and ran out of 20 GB on picorv32 (B12).
    let preLNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"preL{j}")
    for j in [0 : nseg] do
      -- An EMPTY chunk (a design with no bindings still has one: `nseg` = 1)
      -- leaves `pre0.toList = pre0.toList ++ []`, which no push lemma touches,
      -- so `simp` failed with "no progress" (all 7 zero-node Vortex blocks).
      if bnd (j+1) == bnd j then
        elabCommand (← `(command|
          theorem $(preLNm j) : ($(preNm (j+1))).toList = ($(preNm j)).toList ++ $(segNm j) := by
            delta $(preNm (j+1)):ident $(segNm j):ident
            simp only [List.append_nil]))
      else
        elabCommand (← `(command|
          theorem $(preLNm j) : ($(preNm (j+1))).toList = ($(preNm j)).toList ++ $(segNm j) := by
            delta $(preNm (j+1)):ident $(segNm j):ident
            simp only [Array.toList_push, List.append_assoc, List.cons_append, List.nil_append]))
    -- `segs_eq` by ONE small lemma per chunk, from the last chunk back:
    -- `tailEq{j} : R.bindings.toList = pre{j}.toList ++ tail{j}`, with
    -- `tail{j} := seg{j} ++ tail{j+1}`.  Each lemma is one `preL` rewrite and one
    -- `List.append_assoc`, so the whole chain is linear in the chunk count.
    -- The earlier form rewrote everything into a left-nested append and
    -- re-associated it with ONE `simp only [List.append_assoc]`: about
    -- chunks^2 / 2 rewrites, past the 4,000,000-step budget at 2,071 chunks
    -- (VX_socket_wrap: the proof stopped after 2.5 h with sorryAx; a stand-alone
    -- repro of the same statement fails after 796 s at 2,071 chunks, and this
    -- form proves it in 13 s).
    let tailNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"tail{j}")
    let tlNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"tailEq{j}")
    elabCommand (← `(command|
      def $(tailNm (nseg - 1)) : List Compiler.ResidualBinding := $(segNm (nseg - 1))))
    for j' in [1 : nseg] do
      let j := nseg - 1 - j'
      elabCommand (← `(command|
        def $(tailNm j) : List Compiler.ResidualBinding := $(segNm j) ++ $(tailNm (j + 1))))
    elabCommand (← `(command|
      theorem $(tlNm (nseg - 1)) :
          ($rNm).bindings.toList = ($(preNm (nseg - 1))).toList ++ $(tailNm (nseg - 1)) := by
        rw [$rbNm:ident, $(preLNm (nseg - 1)):ident]
        all_goals rfl))
    for j' in [1 : nseg] do
      let j := nseg - 1 - j'
      elabCommand (← `(command|
        theorem $(tlNm j) : ($rNm).bindings.toList = ($(preNm j)).toList ++ $(tailNm j) := by
          rw [$(tlNm (j + 1)):ident, $(preLNm j):ident, List.append_assoc]
          all_goals rfl))
    elabCommand (← `(command|
      theorem $segsEq : ($rNm).bindings.toList = $appTerm := by
        rw [$(tlNm 0):ident, show ($(preNm 0)).toList = [] from rfl, List.nil_append]
        all_goals rfl))
    markPhase "segs_eq"
    -- 3. compose the chunks into ONE environment equality
    let srcEnv ← liftTermElabM (if tables then `(Compiler.ResidualFlat.sourceEnvF ($d).sources $iId $stId)
                                else `(Compiler.sourceEnvArr ($d).sources $iId $stId))
    let mut comp := srcEnv
    for j in [0 : nseg] do
      comp ← liftTermElabM `($(chkNm j) $comp)
    let mut rules : Array (TSyntax `Lean.Parser.Tactic.rwRule) :=
      #[← `(Lean.Parser.Tactic.rwRule| $segsEq:ident)]
    for _ in [0 : nseg - 1] do
      rules := rules.push (← if tables then `(Lean.Parser.Tactic.rwRule| Compiler.ResidualFlat.runBindingsF_append)
                             else `(Lean.Parser.Tactic.rwRule| Compiler.runBindings_append))
    for j in [0 : nseg] do
      rules := rules.push (← `(Lean.Parser.Tactic.rwRule| $(eqNmJ j):ident))
    let envEq := mkIdent (base ++ `env_eq)
    if tables then
      elabCommand (← `(command|
        theorem $envEq ($iId : Compiler.RuntimeInput) ($stId : Compiler.ResidualFlat.RuntimeStateF) :
            $comp = Compiler.ResidualFlat.runBindingsF (($rNm).bindings.toList) $srcEnv := by
          rw [$rules,*]))
    else
      elabCommand (← `(command|
        theorem $envEq ($iId : Compiler.RuntimeInput) ($stId : Compiler.RuntimeState) :
            $comp = Compiler.runBindings (($rNm).bindings.toList) $srcEnv := by
          rw [$rules,*]))
    markPhase "env_eq"
    if tables then
      -- 4. the roots are `stepOfEnvF` of the certificate's (`emitCertRoots`), which are the
      -- compiled program's by `compileDesign_parts`; then the step on tables, read through them,
      -- is `interpretDesign`'s (`denoteResidualF_abs`, `compileDesign_correct`)
      let eId   := mkIdent (Name.mkSimple "e")
      let rootsId := mkIdent (base ++ `roots)
      let eqdNm := mkIdent (base ++ `eq_denote)
      elabCommand (← `(command|
        theorem $eqdNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
            ($stId : Compiler.ResidualFlat.RuntimeStateF),
            $f $eId $iId $stId = Compiler.ResidualFlat.denoteResidualF $rNm $eId $iId $stId := by
          intro $eId:ident $iId:ident $stId:ident
          rw [Compiler.ResidualFlat.denoteResidualF,
            Compiler.ResidualFlat.stepOfEnvF_congr (R := $rNm) (R' := $rootsId) $oProjNm:ident
              $fProjNm:ident $mProjNm:ident,
            $sNm:ident, ← $envEq:ident $iId $stId]
          rfl))
      markPhase "eq_denote"
      let corNm := mkIdent (base ++ `correct)
      elabCommand (← `(command|
        theorem $corNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
            ($stId : Compiler.ResidualFlat.RuntimeStateF),
            Compiler.ResidualFlat.absRes ($f $eId $iId $stId)
              = Compiler.interpretDesign $d $eId $iId (Compiler.ResidualFlat.absS $stId) := by
          intro $eId:ident $iId:ident $stId:ident
          rw [$eqdNm:ident $eId $iId $stId, Compiler.ResidualFlat.denoteResidualF_abs]
          exact Compiler.compileDesign_correct $d $rNm $hRNm $eId $iId (Compiler.ResidualFlat.absS $stId)))
      markPhase "correct"
      markPhase "audit_start"
      auditOrThrow (base ++ `correct) "prove_reified_chunked … tables"
      markPhase "audit_done"
      logInfo m!"prove_reified_chunked … tables: {corNm} proved over {nb} binding(s) in \
        {nseg} chunk(s) of at most {csize}"
      return
    -- 4. the roots, read from that environment exactly as denoteResidual reads them
    let dfNm := mkIdent (base ++ `D_flops)
    let flopsLit ← liftTermElabM do
      let fs ← R.flopUpdates.mapM fun fu => do
        let enq ← (match fu.enable with | none => `(none) | some e => do `(some $(quote e)))
        let rpq ← (match fu.resetPin with | none => `(none) | some r => do `(some $(quote r)))
        let rvq ← (if fu.resetValue < 0 then `(-(Int.ofNat $(quote fu.resetValue.natAbs)))
                   else `(Int.ofNat $(quote fu.resetValue.toNat)))
        let ral := if fu.resetActiveLow then mkIdent ``true else mkIdent ``false
        -- CLOCK AND asyncReset ARE CARRIED, not left to the record's defaults.
        --
        -- `FlopDesc.clock` defaults to 0 and `asyncReset` to false, so a literal
        -- that omits them still ELABORATES -- and the `rfl` below still closes,
        -- for any design whose flops happen to sit on ordinal 0 with a
        -- synchronous reset. On clock ordinal 1, or an async reset, the two
        -- records differ and the proof fails; the fixtures that caught this
        -- compare `fires e 1` against `fires e 0` directly.
        --
        -- They are read from the RESIDUAL update, which carries both, so the
        -- fact stays generic: nothing is specialised to `allEdges` and no
        -- metadata is defaulted to force the `rfl`.
        let aRl := if fu.asyncReset then mkIdent ``true else mkIdent ``false
        `({ width := $(quote fu.width), din := $(quote fu.din), enable := $enq,
            resetPin := $rpq, resetValue := $rvq, resetActiveLow := $ral,
            clock := $(quote fu.clock), asyncReset := $aRl })
      `(#[$fs,*])
    elabCommand (← `(command| theorem $dfNm : ($d).flops = $flopsLit := rfl))
    let dmNm := mkIdent (base ++ `D_mems)
    let memsLit ← liftTermElabM do
      let ms ← R.memoryUpdates.mapM fun mu => do
        -- `MemoryDesc.clock` likewise: omitted, it defaults to 0 and the fact
        -- holds only for memories on the reference domain.  `init` (DCERT3) is
        -- spelled only when present, so a memory without power-on words prints
        -- exactly as before.
        -- `commits` (decision #9) likewise, only when present.
        let ws : Array Term := mu.init.map fun v => quote v
        let cs ← mu.commits.mapM fun c =>
          `({ mask := $(quote c.mask), nextImg := $(quote c.nextImg) })
        match mu.init.isEmpty, mu.commits.isEmpty with
        | true, true =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock) })
        | false, true =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock), init := #[$ws,*] })
        | true, false =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock), commits := #[$cs,*] })
        | false, false =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock), init := #[$ws,*], commits := #[$cs,*] })
      -- `asyncImg` (decision #2), only when present
      let ms ← (R.memoryUpdates.zip ms).mapM fun (mu, t) =>
        match mu.asyncImg with
        | none   => pure t
        | some a => `({ $t with asyncImg := some $(quote a) })
      -- `depth` (DCERT4), only when it is not the whole `2 ^ aw` table
      let ms ← (R.memoryUpdates.zip ms).mapM fun (mu, t) =>
        if mu.depth == 2 ^ mu.aw then pure t
        else `({ $t with depth := $(quote mu.depth) })
      `(#[$ms,*])
    elabCommand (← `(command| theorem $dmNm : ($d).memories = $memsLit := rfl))
    let doNm := mkIdent (base ++ `D_outputs)
    let outsLit ← liftTermElabM do
      let os ← R.outputs.mapM fun o => `({ slot := $(quote o.slot), width := $(quote o.width) })
      `(#[$os,*])
    elabCommand (← `(command| theorem $doNm : ($d).outputs = $outsLit := rfl))
    let eId   := mkIdent (Name.mkSimple "e")
    let carNm := mkIdent (base ++ `eq_compileAndRun)
    elabCommand (← `(command|
      theorem $carNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState),
          $f $eId $iId $stId = Compiler.compileAndRun $d $eId $iId $stId := by
        intro $eId:ident $iId:ident $stId:ident
        -- `compileAndRun_of_ok`, NOT `simp only [compileAndRun, hR]`: unfolding
        -- left `match compileDesign D` for the kernel to reduce, which runs the
        -- index-based compiler over the whole design, O(N^2) -- the step that
        -- took picorv32 past 20 GB.
        rw [Compiler.Seq.compileAndRun_of_ok $hRNm:ident]
        simp only [Compiler.denoteResidual, $sNm:ident]
        rw [← $envEq:ident $iId $stId]
        simp only [$oProjNm:ident, $fProjNm:ident, $mProjNm:ident]
        -- The same explicit, finite budget as `prove_reified` (see there).
        -- Without it this `simp` ran at the default 100,000 steps, and a design
        -- with a few hundred flops and memories stopped on that limit with
        -- every chunk proved (ifetch_tag_stage: 359 flops, 9 memories).
        simp (maxSteps := 4000000)
             [$f:ident, Compiler.compileOutput, Compiler.compileFlop,
              Compiler.compileMemory, $memA:ident, $memB:ident, Compiler.memHeld, Compiler.flopNext_eq,
              $dfNm:ident, $dmNm:ident, $doNm:ident]))
    markPhase "eq_compileAndRun"
    let corNm := mkIdent (base ++ `correct)
    elabCommand (← `(command|
      theorem $corNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState),
          $f $eId $iId $stId = Compiler.interpretDesign $d $eId $iId $stId := by
        intro $eId:ident $iId:ident $stId:ident
        rw [$carNm:ident $eId $iId $stId]
        exact Compiler.compileAndRun_correct $d $okNm $eId $iId $stId))
    markPhase "correct"
    -- The `correct` marker fires when its `elabCommand` RETURNS, and Lean
    -- checks theorem bodies asynchronously, so reaching it means the proof was
    -- dispatched, not checked. The audit forces that checking: its walk reads the
    -- kernel's environment (`checked.get`), which waits for it. These two
    -- markers are what separate "elaborated" from "checked and audited".
    markPhase "audit_start"
    auditOrThrow (base ++ `correct) "prove_reified_chunked"
    markPhase "audit_done"
    logInfo m!"prove_reified_chunked: {corNm} proved over {nb} binding(s) in \
      {nseg} chunk(s) of at most {csize}\
      {if ns.isSome then ", facts imported" else ""}"
  | _ => throwUnsupportedSyntax

/-- `prove_model_facts_slice <cert> as <name> size <n> from <lo> upto <hi>` —
emit `<name>.seg{j}` and `<name>.chunk{j}_eq` for `j` in `[lo, hi)`.

The MODEL counterpart of `compile_chunk_fact`. The compiler facts were moved
into their own modules because the axiom audit forces the kernel to check what
elaboration only dispatched, and an IMPORTED theorem is checked when its module
is built instead. The model facts were left behind in the composition, and the
phase markers say that is where the remaining cost is: on `serdiv_gate` every
construction phase finishes in 7.0 s and the audit then does not finish at all.

Measured contrast that motivates the split, from `ariane_regfile_gate`: the
compiler facts cost 619,844-2,228,880 kB per module across ten modules, while
the composition that still holds the model locally charges 12,267,132 kB.
Splitting is what made that cheap -- putting the whole model in ONE module was
tried and fails (see MODEL_FACTS_MEASUREMENT.md arm D1).

Requires `<name>.chunk{j}` in scope for the range, emitted by
`reify_chunks_slice` in the same module or imported. The theorem emitted here
is the SAME statement `prove_reified_chunked` emits -- same name, same `simp
only` -- so a composition with `facts_imported` consumes exactly what it would
otherwise have proved. -/
syntax (name := proveModelFactsSlice) "prove_model_facts_slice " ident " as " ident
  " size " num " from " num " upto " num : command

@[command_elab proveModelFactsSlice]
def elabProveModelFactsSlice : CommandElab := fun stx => do
  match stx with
  | `(command| prove_model_facts_slice $d:ident as $f:ident size $sz
        from $lo upto $hi) => do
    let R ← residualOf "prove_model_facts_slice" d
    let csize := max 1 sz.getNat
    let nb    := R.bindings.size
    let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
    let base  := f.getId
    let eArg  := mkIdent (Name.mkSimple "e")
    let bnd   : Nat → Nat := fun j => min (j * csize) nb
    let segNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"seg{j}")
    let chkNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}")
    let eqNmJ : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}_eq")
    let lo' := lo.getNat
    let hi' := hi.getNat
    if hi' > nseg then
      throwError "prove_model_facts_slice: upto {hi'} exceeds the {nseg} chunk(s) \
        this design has at size {csize}."
    if lo' > hi' then
      throwError "prove_model_facts_slice: from {lo'} is past upto {hi'}."
    let env ← getEnv
    for j in [lo' : hi'] do
      if !(env.contains (chkNm j).getId) then
        throwError "prove_model_facts_slice: `{(chkNm j).getId}` is not in scope. \
          Emit it with `reify_chunks_slice` in this module, or import it."
    for j in [lo' : hi'] do
      let lit ← liftTermElabM (ReifyProof.qBindingsList (R.bindings.extract (bnd j) (bnd (j+1))))
      elabCommand (← `(command| def $(segNm j) : List Compiler.ResidualBinding := $lit))
      elabCommand (← `(command|
        theorem $(eqNmJ j) ($eArg : Compiler.SlotEnv) :
            $(chkNm j) $eArg = Compiler.runBindings $(segNm j) $eArg := by
          -- `delta`, not `simp only [chunk_j]`: see `prove_reified_chunked`.
          delta $(chkNm j):ident
          simp only [$(segNm j):ident, Compiler.runBindings,
                     Compiler.denoteExpr, Compiler.refBVs,
                     List.map_cons, List.map_nil]))
    logInfo m!"prove_model_facts_slice: {f} model facts [{lo'}, {hi'}) of {nseg} emitted"
  | _ => throwUnsupportedSyntax

/-- `prove_reified_incr <designCert> as <name>` — the opt-in INCREMENTAL path.

Emits, for a COMBINATIONAL design:

    <F>.val0 .. <F>.valN   one named value per binding, each naming its
                           predecessors rather than inlining them
    <F>                    the fast function, built DIRECTLY from those names
    <F>.walk               runBindings reaches an environment whose terminal
                           slots hold exactly those values -- proved one binding
                           at a time, every intermediate environment generalized
    <F>.eq_compileAndRun   <F> = compileAndRun D
    <F>.correct            <F> = interpretDesign D

`reify_design` / `prove_reified` are untouched and remain the path every sweep
uses; this exists to be compared against them.

WHY THE FAST FUNCTION IS EMITTED HERE rather than bridged to `reify_design`'s.
An earlier shape proved `<F>.vals : reified = <result built from the names>`, and
that proof has to unfold every value definition -- which rebuilds the inlined DAG
and costs exactly what the single `simp` costs. Emitting the function FROM the
names removes the bridge: its body already mentions them, so no proof has to
relate the two spellings.

The walk carries, at each step, ONLY the facts `liveAfter` says are still needed:
the universal source agreements (one each for bit vectors and memory images) and
one fact per live produced slot. A dead value's fact is not transported, which is
what keeps the cost at O(N * live-cutwidth) rather than O(N^2).

FAILS LOUDLY on flops and memory updates: `denoteResidual` folds `flopNext` over
`flopUpdates`, and nothing here proves anything about it. -/
syntax (name := proveReifiedIncr) "prove_reified_incr " ident " as " ident : command

@[command_elab proveReifiedIncr]
def elabProveReifiedIncr : CommandElab := fun stx => do
  match stx with
  | `(command| prove_reified_incr $d:ident as $f:ident) => do
    let R ← liftTermElabM do
      let dExpr ← Term.elabTerm d none
      let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
      match compileDesign cert with
      | .error e => throwError "prove_reified_incr: compileDesign refused {d}"
      | .ok R    => pure R
    let nsrc  := R.sources.size
    let nb    := R.bindings.size
    let base  := f.getId
    let e0    := mkIdent (Name.mkSimple "e0")
    let iId   := mkIdent (Name.mkSimple "i")
    let stId  := mkIdent (Name.mkSimple "st")
    let live  := ReifyProof.liveAfter R
    -- A memory WITH a commit table (decision #9) is rewritten to `memPick`, the
    -- form the generated model has; without one, `memNext` unfolds as before.
    let hasTable := R.memoryUpdates.any (fun m => !m.commits.isEmpty)
    let memA := mkIdent (if hasTable then ``Compiler.memNext_eq_memPick else ``Compiler.memNext)
    let memB := mkIdent (if hasTable then ``Compiler.memNext_of_isEmpty else ``Compiler.memNext)
    -- The model is NOT emitted here. `reify_design_named` emits it, in the
    -- Mathlib-free layer, and BOTH probes use that one reifier -- otherwise the
    -- simulation probe would run one function and the proof probe would prove a
    -- different one that happened to be built the same way.
    let env ← getEnv
    let valsMissing := (Array.ofFn (n := nb) (fun k => k.val)).filter fun k =>
      !(env.contains (base ++ Name.mkSimple s!"val{k}"))
    if !(env.contains base) then
      throwError "prove_reified_incr: no model named `{base}` is in scope. This \
        command PROVES a model emitted by `reify_design_named {d} as {f}`; it does \
        not emit one. Emitting a second model here is exactly how the proved \
        function and the executed function come apart."
    if !valsMissing.isEmpty then
      throwError "prove_reified_incr: `{base}` is in scope but its named values are \
        not ({valsMissing.size} of {nb} missing). That is the signature of a LEGACY \
        model emitted by `reify_design`: an incremental theorem must not be \
        credited for it."
    let envT ← liftTermElabM `(Compiler.sourceEnvArr ($d).sources $iId $stId)
    -- ---- the residual, and its shape, as named facts -----------------------
    let rNm := mkIdent (base ++ `R)
    elabCommand (← `(command|
      def $rNm : Compiler.ResidualProgram :=
        match Compiler.Seq.compileDesignL $d with | .ok R => R | .error _ => default))
    let okNm := mkIdent (base ++ `compilesOk)
    elabCommand (← `(command| theorem $okNm : Compiler.compilesOk $d = true := by
        -- two SEQUENTIAL walks of the node list, kernel only: the index-based
        -- `compilesOk` is O(N^2) in the kernel (`Seq.compilesOk_eq_okL`)
        rw [Compiler.Seq.compilesOk_eq_okL]; decide +kernel))
    let hRNm := mkIdent (base ++ `hR)
    elabCommand (← `(command|
      theorem $hRNm : Compiler.compileDesign $d = .ok $rNm :=
        Compiler.Seq.compileDesignL_ok_witness $d ((Compiler.Seq.compilesOk_eq_okL $d).symm.trans $okNm)))
    let bindsLit ← liftTermElabM (ReifyProof.qBindings R.bindings)
    let bindsList ← liftTermElabM (ReifyProof.qBindingsList R.bindings)
    let bNm := mkIdent (base ++ `R_bindings)
    elabCommand (← `(command| theorem $bNm : ($rNm).bindings = $bindsLit := rfl))
    let sNm := mkIdent (base ++ `R_sources)
    elabCommand (← `(command| theorem $sNm : ($rNm).sources = ($d).sources := rfl))
    -- ---- the walk ----------------------------------------------------------
    let envN  := fun (k : Nat) => mkIdent (Name.mkSimple s!"e{k}")
    let szN   := fun (k : Nat) => mkIdent (Name.mkSimple s!"hsz{k}")
    let agN   := fun (k : Nat) => mkIdent (Name.mkSimple s!"hag{k}")
    let agmN  := fun (k : Nat) => mkIdent (Name.mkSimple s!"hagm{k}")
    let bFact := fun (k sl : Nat) => mkIdent (Name.mkSimple s!"hb{k}_{sl}")
    let valN  := fun (k : Nat) => mkIdent (base ++ Name.mkSimple s!"val{k}")
    -- Terminal slots are no longer just the outputs: a flop's din, enable and
    -- resetPin are read by nothing later in the binding list, so without them the
    -- walk would drop exactly the facts the flop result needs.  `terminalRefs`
    -- already computes this for `liveAfter`; the conclusion uses the same source.
    let termRefs := (ReifyProof.terminalRefs R).toList.eraseDups
    let termSlots := termRefs
    -- the promised conclusion, one conjunct per distinct output slot
    -- The STATEMENT must name the actual source environment, not the proof's
    -- local `e0`: `e0` is introduced by `set` inside the proof and is not bound
    -- where the theorem is stated. `set` then folds these occurrences into `e0`,
    -- so the walk's facts match without any further rewriting.
    let mkFact : Nat → (Nat × Bool) → TermElabM Term := fun k p =>
      let (sl, isMem) := p
      if sl < nsrc then
        (if isMem then `(Compiler.refMem $(envN k) $(quote sl) = Compiler.refMem $envT $(quote sl))
         else `(Compiler.refBV $(envN k) $(quote sl) = Compiler.refBV $envT $(quote sl)))
      else
        (if isMem then `(Compiler.refMem $(envN k) $(quote sl) = $(valN (sl - nsrc)) $envT)
         else `(Compiler.refBV $(envN k) $(quote sl) = $(valN (sl - nsrc)) $envT))
    let walkNm := mkIdent (base ++ `walk)
    let traceCtx := (← getOptions).getBool `d3.traceCtx false
    let segSize : Nat := (← getOptions).get `d3.segment 0
    -- The per-step tactics, shared by BOTH walks so the monolithic proof and the
    -- segmented one cannot drift apart.  `baseEnv` is the environment every fact
    -- is stated against -- the proof-local `e0` in the monolithic walk, and the
    -- source environment itself inside a segment, which has no `e0` binder --
    -- and `srcSz` names the fact that that environment has `nsrc` slots.
    let mkStep : Term → Ident → Nat → CommandElabM (Array (TSyntax `tactic)) :=
      fun baseEnv srcSz k => do
        let mut tacs : Array (TSyntax `tactic) := #[]
        let b := R.bindings[k]!
        let isMem := match b.ty with | .mem _ _ => true | .bv _ => false
        let rhsQ ← liftTermElabM (ReifyProof.qExpr b.rhs)
        let pushV ← liftTermElabM (if isMem then `(CertVal.mem ($(valN k) $baseEnv))
                                   else `(CertVal.bv ($(valN k) $baseEnv)))
        -- operand reads: source agreement, or a live produced-slot fact
        let reads := ReifyProof.exprRefsTyped b.rhs
        let mut simpArgs : Array (TSyntax `Lean.Parser.Tactic.simpLemma) := #[]
        simpArgs := simpArgs.push (← `(Lean.Parser.Tactic.simpLemma| Compiler.denoteExpr))
        simpArgs := simpArgs.push (← `(Lean.Parser.Tactic.simpLemma| Compiler.refBVs))
        simpArgs := simpArgs.push (← `(Lean.Parser.Tactic.simpLemma| List.map_cons))
        simpArgs := simpArgs.push (← `(Lean.Parser.Tactic.simpLemma| List.map_nil))
        simpArgs := simpArgs.push (← `(Lean.Parser.Tactic.simpLemma| $(valN k):ident))
        for (sl, m) in reads do
          if sl < nsrc then
            let ag := if m then agmN k else agN k
            simpArgs := simpArgs.push (← `(Lean.Parser.Tactic.simpLemma|
              $ag:ident $(quote sl) (by simp only [$srcSz:ident]; omega)))
          else
            simpArgs := simpArgs.push (← `(Lean.Parser.Tactic.simpLemma| $(bFact k sl):ident))
        let hvN := mkIdent (Name.mkSimple s!"hv{k}")
        tacs := tacs.push (← `(tactic|
          have $hvN:ident : Compiler.denoteExpr $(envN k) $rhsQ = $pushV := by
            simp only [$simpArgs,*]))
        tacs := tacs.push (← `(tactic| rw [Compiler.runBindings_step _ _ $(envN k) _ $hvN]))
        tacs := tacs.push (← `(tactic|
          have $(szN (k+1)):ident : (($(envN k)).push $pushV).size = $(quote (nsrc + k + 1)) := by
            simp [$(szN k):ident]))
        tacs := tacs.push (← `(tactic|
          have $(agN (k+1)):ident := Compiler.srcAgree_push (base := $baseEnv) $pushV
            (by simp only [$(szN k):ident, $srcSz:ident]; omega) $(agN k):ident))
        tacs := tacs.push (← `(tactic|
          have $(agmN (k+1)):ident := Compiler.srcAgreeMem_push (base := $baseEnv) $pushV
            (by simp only [$(szN k):ident, $srcSz:ident]; omega) $(agmN k):ident))
        -- transport exactly the live set, and nothing else
        let mut keep : Array (TSyntax `Lean.Parser.Tactic.locationWildcard) := #[]
        let mut names : Array Ident := #[szN (k+1), agN (k+1), agmN (k+1)]
        for (sl, m) in live[k]! do
          if sl == nsrc + k then
            let fnm := bFact (k+1) sl
            let selfLem := if m then mkIdent ``Compiler.refMem_push_self
                           else mkIdent ``Compiler.refBV_push_self
            let proj := if m then mkIdent ``CertVal.asMem else mkIdent ``CertVal.asBV
            let readFn := if m then mkIdent ``Compiler.refMem else mkIdent ``Compiler.refBV
            tacs := tacs.push (← `(tactic|
              have $fnm:ident : $readFn (($(envN k)).push $pushV) $(quote sl)
                  = $(valN k) $baseEnv := by
                have hh := $selfLem:ident $(envN k) $pushV
                rw [$(szN k):ident] at hh
                simpa [$proj:ident] using hh))
            names := names.push fnm
          else
            let fnm := bFact (k+1) sl
            let lem := if m then mkIdent ``Compiler.bindAgreeMem_push
                       else mkIdent ``Compiler.bindAgree_push
            tacs := tacs.push (← `(tactic|
              have $fnm:ident := $lem:ident (env := $(envN k)) $pushV $(quote sl) _
                (by simp only [$(szN k):ident]; omega) $(bFact k sl):ident))
            names := names.push fnm
        let _ := keep
        let locs : Array Ident := names
        tacs := tacs.push (← `(tactic|
          generalize (($(envN k)).push $pushV) = $(envN (k+1)):ident at $[$locs:ident]* ⊢))
        -- BOUNDED CONTEXT.  `generalize ... at` transports the live facts, but it
        -- does not DISCARD the ones it replaced: measured, a 48-binding walk whose
        -- live set is 1 at every step still ended with 296 hypotheses in scope.
        -- Every context-scanning tactic in the remaining steps then pays for them.
        --
        -- So drop, at the end of each step, exactly what the invariant at step k+1
        -- does not mention: this step's `hv`, its size fact, its two source
        -- agreements, the produced-slot facts it just superseded, and finally the
        -- environment itself.  `e0` and `hsz0` are NOT dropped -- every fact is
        -- stated relative to `e0`, and the source-agreement side conditions read
        -- `hsz0` to the very end.  Dependents are listed before their dependencies
        -- so `clear` never has to refuse.
        let mut dead : Array Ident := #[hvN]
        if k > 0 then
          for (sl, _) in live[k-1]! do
            dead := dead.push (bFact k sl)
          dead := dead.push (szN k)
        dead := dead.push (agN k)
        dead := dead.push (agmN k)
        if k > 0 then
          dead := dead.push (envN k)
        tacs := tacs.push (← `(tactic| clear $[$dead:ident]*))
        if traceCtx then
          let kq := quote k
          let nliveq := quote (live[k]!.size)
          tacs := tacs.push (← `(tactic|
            run_tac do
              let g ← Lean.Elab.Tactic.getMainGoal
              let lc := (← g.getDecl).lctx
              let ndecl := lc.decls.toList.filterMap id |>.length
              let gt ← Lean.instantiateMVars (← g.getType)
              Lean.logInfo s!"D3CTX step={$kq} live={$nliveq} ctx={ndecl} goal={gt.approxDepth}"))
        return tacs
    if segSize == 0 then
      -- ---- one monolithic walk (unchanged) --------------------------------
      let mut tacs : Array (TSyntax `tactic) := #[]
      let he0 := mkIdent (Name.mkSimple "he0")
      tacs := tacs.push (← `(tactic| intro $iId:ident $stId:ident))
      tacs := tacs.push (← `(tactic|
        set $(envN 0):ident : Compiler.SlotEnv :=
          Compiler.sourceEnvArr ($d).sources $iId $stId with $he0:ident))
      tacs := tacs.push (← `(tactic|
        have $(szN 0):ident : ($(envN 0)).size = $(quote nsrc) := by
          rw [$he0:ident, Compiler.sourceEnvArr_size]; rfl))
      tacs := tacs.push (← `(tactic|
        have $(agN 0):ident : ∀ j, j < ($(envN 0)).size →
          Compiler.refBV $(envN 0) j = Compiler.refBV $(envN 0) j := fun _ _ => rfl))
      tacs := tacs.push (← `(tactic|
        have $(agmN 0):ident : ∀ j, j < ($(envN 0)).size →
          Compiler.refMem $(envN 0) j = Compiler.refMem $(envN 0) j := fun _ _ => rfl))
      let e0T ← liftTermElabM `($(envN 0):ident)
      for k in [0 : nb] do
        tacs := tacs ++ (← mkStep e0T (szN 0) k)
      let anonCtor : Array Term ← termSlots.toArray.mapM fun p =>
        let (sl, isMem) := p
        if sl < nsrc then
          (if isMem then `($(agmN nb) $(quote sl) (by simp only [$(szN 0):ident]; omega))
           else `($(agN nb) $(quote sl) (by simp only [$(szN 0):ident]; omega)))
        else `($(bFact nb sl))
      let trivTerm ← liftTermElabM `(trivial)
      let closing : Array Term := if anonCtor.isEmpty then #[trivTerm] else anonCtor
      tacs := tacs.push (← `(tactic|
        exact ⟨$(envN nb), by simp [Compiler.runBindings], $closing,*⟩))
      let factTerms ← liftTermElabM (termSlots.toArray.mapM (mkFact nb))
      let conj ← liftTermElabM (mkConjR factTerms.toList)
      let eNm := envN nb
      elabCommand (← `(command|
        theorem $walkNm : ∀ ($iId : Compiler.RuntimeInput) ($stId : Compiler.RuntimeState),
          ∃ $eNm:ident,
            Compiler.runBindings $bindsList
              (Compiler.sourceEnvArr ($d).sources $iId $stId) = $eNm
            ∧ $conj := by
          $tacs*))
      if traceCtx then
        logInfo s!"D3SIZE walk tactics={tacs.size} bindings={nb}"
    else
      -- ---- the walk in SEGMENTS -------------------------------------------
      -- Each segment is its own theorem over its own binding list, so no goal
      -- ever carries the whole remaining list.  They are composed through
      -- `runBindings_append`, which is proved once and generically.
      let nseg   := (nb + segSize - 1) / segSize
      let bnd    : Nat → Nat := fun j => min (j * segSize) nb
      let segNm  : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"seg{j}")
      let segThm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"walk_seg{j}")
      let hwN    : Nat → Ident := fun j => mkIdent (Name.mkSimple s!"hw{j}")
      let srcSz  := mkIdent (Name.mkSimple "hsrcsz")
      let boundary : Nat → Array (Nat × Bool) := fun b => if b == 0 then #[] else live[b-1]!
      let factOf : Ident → (Nat × Bool) → TermElabM Term := fun e p =>
        let (sl, isMem) := p
        if sl < nsrc then
          (if isMem then `(Compiler.refMem $e $(quote sl) = Compiler.refMem $envT $(quote sl))
           else `(Compiler.refBV $e $(quote sl) = Compiler.refBV $envT $(quote sl)))
        else
          (if isMem then `(Compiler.refMem $e $(quote sl) = $(valN (sl - nsrc)) $envT)
           else `(Compiler.refBV $e $(quote sl) = $(valN (sl - nsrc)) $envT))
      -- 1. the segment lists, named
      for j in [0 : nseg] do
        let segLit ← liftTermElabM
          (ReifyProof.qBindingsList (R.bindings.extract (bnd j) (bnd (j+1))))
        elabCommand (← `(command|
          def $(segNm j) : List Compiler.ResidualBinding := $segLit))
      -- 2. one theorem per segment, carrying only the boundary invariant
      let envTT ← liftTermElabM `($envT)
      for j in [0 : nseg] do
        let lo := bnd j
        let hi := bnd (j+1)
        let eLo := envN lo
        let eHi := envN hi
        let stmt ← liftTermElabM do
          let szLo  ← `(($eLo).size = $(quote (nsrc + lo)))
          let agLo  ← `(∀ k, k < ($envT).size →
                          Compiler.refBV $eLo k = Compiler.refBV $envT k)
          let agmLo ← `(∀ k, k < ($envT).size →
                          Compiler.refMem $eLo k = Compiler.refMem $envT k)
          let szHi  ← `(($eHi).size = $(quote (nsrc + hi)))
          let agHi  ← `(∀ k, k < ($envT).size →
                          Compiler.refBV $eHi k = Compiler.refBV $envT k)
          let agmHi ← `(∀ k, k < ($envT).size →
                          Compiler.refMem $eHi k = Compiler.refMem $envT k)
          let hypTerms ← (boundary lo).mapM (factOf eLo)
          let cclTerms ← (boundary hi).mapM (factOf eHi)
          let rest ← mkConjR (szHi :: agHi :: agmHi :: cclTerms.toList)
          let mut acc ← `(∃ $eHi:ident,
            Compiler.runBindings $(segNm j) $eLo = $eHi ∧ $rest)
          for h in (#[szLo, agLo, agmLo] ++ hypTerms).reverse do
            acc ← `($h → $acc)
          `(∀ ($iId : Compiler.RuntimeInput) ($stId : Compiler.RuntimeState)
              ($eLo : Compiler.SlotEnv), $acc)
        let introIds : Array Ident :=
          #[iId, stId, eLo, szN lo, agN lo, agmN lo]
            ++ (boundary lo).map (fun p => bFact lo p.1)
        let mut tacs : Array (TSyntax `tactic) := #[]
        tacs := tacs.push (← `(tactic| intro $[$introIds:ident]*))
        tacs := tacs.push (← `(tactic|
          have $srcSz:ident : ($envT).size = $(quote nsrc) := by
            rw [Compiler.sourceEnvArr_size]; rfl))
        tacs := tacs.push (← `(tactic| simp only [$(segNm j):ident]))
        for k in [lo : hi] do
          tacs := tacs ++ (← mkStep envTT srcSz k)
        let cclIds : Array Term ←
          ((boundary hi).map (fun p => bFact hi p.1)).mapM fun h => `($h)
        tacs := tacs.push (← `(tactic|
          exact ⟨$eHi, by simp [Compiler.runBindings],
                 $(szN hi), $(agN hi), $(agmN hi), $cclIds,*⟩))
        elabCommand (← `(command| theorem $(segThm j) : $stmt := by $tacs*))
      -- 3. the flat list IS the segments appended -- one `rfl`, O(N) once
      let segsEqNm := mkIdent (base ++ `segs_eq)
      let appTerm ← liftTermElabM do
        let rec go (j : Nat) : TermElabM Term :=
          if j + 1 ≥ nseg then `($(segNm j))
          else do `($(segNm j) ++ $(← go (j+1)))
        go 0
      elabCommand (← `(command|
        theorem $segsEqNm : $bindsList = $appTerm := rfl))
      -- 4. compose, without ever unfolding the flat list
      let mut tacs : Array (TSyntax `tactic) := #[]
      tacs := tacs.push (← `(tactic| intro $iId:ident $stId:ident))
      tacs := tacs.push (← `(tactic|
        have $srcSz:ident : ($envT).size = $(quote nsrc) := by
          rw [Compiler.sourceEnvArr_size]; rfl))
      for j in [0 : nseg] do
        let lo := bnd j
        let hi := bnd (j+1)
        let args : Array Term ←
          if j == 0 then do
            pure #[← `($iId), ← `($stId), ← `($envT), ← `($srcSz),
                   ← `(fun _ _ => rfl), ← `(fun _ _ => rfl)]
          else do
            let fs : Array Term ← ((boundary lo).map (fun p => bFact lo p.1)).mapM fun h => `($h)
            pure (#[← `($iId), ← `($stId), ← `($(envN lo)), ← `($(szN lo)),
                    ← `($(agN lo)), ← `($(agmN lo))] ++ fs)
        let pat : Array Ident :=
          #[envN hi, hwN j, szN hi, agN hi, agmN hi]
            ++ (boundary hi).map (fun p => bFact hi p.1)
        tacs := tacs.push (← `(tactic|
          obtain ⟨$[$pat:ident],*⟩ := $(segThm j) $args*))
      let mut rules : Array (TSyntax `Lean.Parser.Tactic.rwRule) :=
        #[← `(Lean.Parser.Tactic.rwRule| $segsEqNm:ident)]
      for j in [0 : nseg] do
        if j + 1 < nseg then
          rules := rules.push (← `(Lean.Parser.Tactic.rwRule| Compiler.runBindings_append))
        rules := rules.push (← `(Lean.Parser.Tactic.rwRule| $(hwN j):ident))
      let anonCtor : Array Term ← termSlots.toArray.mapM fun p =>
        let (sl, isMem) := p
        if sl < nsrc then
          (if isMem then `($(agmN nb) $(quote sl) (by simp only [$srcSz:ident]; omega))
           else `($(agN nb) $(quote sl) (by simp only [$srcSz:ident]; omega)))
        else `($(bFact nb sl))
      let trivTerm ← liftTermElabM `(trivial)
      let closing : Array Term := if anonCtor.isEmpty then #[trivTerm] else anonCtor
      tacs := tacs.push (← `(tactic|
        exact ⟨$(envN nb), by rw [$rules,*], $closing,*⟩))
      let factTerms ← liftTermElabM (termSlots.toArray.mapM (mkFact nb))
      let conj ← liftTermElabM (mkConjR factTerms.toList)
      let eNm := envN nb
      elabCommand (← `(command|
        theorem $walkNm : ∀ ($iId : Compiler.RuntimeInput) ($stId : Compiler.RuntimeState),
          ∃ $eNm:ident,
            Compiler.runBindings $bindsList
              (Compiler.sourceEnvArr ($d).sources $iId $stId) = $eNm
            ∧ $conj := by
          $tacs*))
      if traceCtx then
        logInfo s!"D3SIZE segmented walk segments={nseg} segSize={segSize} bindings={nb}"
    -- ---- shape lemmas, then the two theorems -------------------------------
    let btlNm := mkIdent (base ++ `R_bindings_toList)
    elabCommand (← `(command| theorem $btlNm : ($rNm).bindings.toList = $bindsList := rfl))
    let oProjNm := mkIdent (base ++ `R_outputs_proj)
    elabCommand (← `(command|
      theorem $oProjNm : ($rNm).outputs = ($d).outputs.map Compiler.compileOutput := rfl))
    let fProjNm := mkIdent (base ++ `R_flops_proj)
    elabCommand (← `(command|
      theorem $fProjNm : ($rNm).flopUpdates = ($d).flops.map Compiler.compileFlop := rfl))
    let mProjNm := mkIdent (base ++ `R_mems_proj)
    elabCommand (← `(command|
      theorem $mProjNm : ($rNm).memoryUpdates = ($d).memories.map Compiler.compileMemory := rfl))
    let hNames : Array Ident :=
      if termSlots.isEmpty then #[mkIdent (Name.mkSimple "htermNone")]
      else (Array.ofFn (n := termSlots.length) (fun t => t.val)).map
             fun t => mkIdent (Name.mkSimple s!"hterm{t}")
    -- only the real facts go into the final `simp`; the `True` placeholder for a
    -- design with no outputs is not a rewrite rule.
    let hFacts : Array Ident := if termSlots.isEmpty then #[] else hNames
    -- `rfl` projections of the certificate, so the final `simp` never has to
    -- unfold the whole `DesignCert` literal to see that there are no flops.
    let dfNm := mkIdent (base ++ `D_flops)
    let flopsLit ← liftTermElabM do
      let fs ← R.flopUpdates.mapM fun fu => do
        let enq ← (match fu.enable with
          | none => `(none) | some e => do `(some $(quote e)))
        let rpq ← (match fu.resetPin with
          | none => `(none) | some r => do `(some $(quote r)))
        let rvq ← (if fu.resetValue < 0 then `(-(Int.ofNat $(quote fu.resetValue.natAbs)))
                   else `(Int.ofNat $(quote fu.resetValue.toNat)))
        let ral := if fu.resetActiveLow then mkIdent ``true else mkIdent ``false
        -- CLOCK AND asyncReset ARE CARRIED, not left to the record's defaults.
        --
        -- `FlopDesc.clock` defaults to 0 and `asyncReset` to false, so a literal
        -- that omits them still ELABORATES -- and the `rfl` below still closes,
        -- for any design whose flops happen to sit on ordinal 0 with a
        -- synchronous reset. On clock ordinal 1, or an async reset, the two
        -- records differ and the proof fails; the fixtures that caught this
        -- compare `fires e 1` against `fires e 0` directly.
        --
        -- They are read from the RESIDUAL update, which carries both, so the
        -- fact stays generic: nothing is specialised to `allEdges` and no
        -- metadata is defaulted to force the `rfl`.
        let aRl := if fu.asyncReset then mkIdent ``true else mkIdent ``false
        `({ width := $(quote fu.width), din := $(quote fu.din), enable := $enq,
            resetPin := $rpq, resetValue := $rvq, resetActiveLow := $ral,
            clock := $(quote fu.clock), asyncReset := $aRl })
      `(#[$fs,*])
    elabCommand (← `(command| theorem $dfNm : ($d).flops = $flopsLit := rfl))
    let dmNm := mkIdent (base ++ `D_mems)
    let memsLit ← liftTermElabM do
      let ms ← R.memoryUpdates.mapM fun mu => do
        -- `MemoryDesc.clock` likewise: omitted, it defaults to 0 and the fact
        -- holds only for memories on the reference domain.  `init` (DCERT3) is
        -- spelled only when present, so a memory without power-on words prints
        -- exactly as before.
        -- `commits` (decision #9) likewise, only when present.
        let ws : Array Term := mu.init.map fun v => quote v
        let cs ← mu.commits.mapM fun c =>
          `({ mask := $(quote c.mask), nextImg := $(quote c.nextImg) })
        match mu.init.isEmpty, mu.commits.isEmpty with
        | true, true =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock) })
        | false, true =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock), init := #[$ws,*] })
        | true, false =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock), commits := #[$cs,*] })
        | false, false =>
          `({ aw := $(quote mu.aw), dw := $(quote mu.dw), nextImg := $(quote mu.nextImg),
              clock := $(quote mu.clock), init := #[$ws,*], commits := #[$cs,*] })
      -- `asyncImg` (decision #2), only when present
      let ms ← (R.memoryUpdates.zip ms).mapM fun (mu, t) =>
        match mu.asyncImg with
        | none   => pure t
        | some a => `({ $t with asyncImg := some $(quote a) })
      -- `depth` (DCERT4), only when it is not the whole `2 ^ aw` table
      let ms ← (R.memoryUpdates.zip ms).mapM fun (mu, t) =>
        if mu.depth == 2 ^ mu.aw then pure t
        else `({ $t with depth := $(quote mu.depth) })
      `(#[$ms,*])
    elabCommand (← `(command| theorem $dmNm : ($d).memories = $memsLit := rfl))
    let doNm := mkIdent (base ++ `D_outputs)
    let outsLit ← liftTermElabM do
      let os ← R.outputs.mapM fun o =>
        `({ slot := $(quote o.slot), width := $(quote o.width) })
      `(#[$os,*])
    elabCommand (← `(command| theorem $doNm : ($d).outputs = $outsLit := rfl))
    let hSimp ← hFacts.mapM fun h => `(Lean.Parser.Tactic.simpLemma| $h:ident)
    let eqNm := mkIdent (base ++ `eq_compileAndRun)
    let eVar := mkIdent (Name.mkSimple "eW")
    let eId  := mkIdent (Name.mkSimple "e")
    let hEq  := mkIdent (Name.mkSimple "hEqW")
    elabCommand (← `(command|
      theorem $eqNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState),
          $f $eId $iId $stId = Compiler.compileAndRun $d $eId $iId $stId := by
        intro $eId:ident $iId:ident $stId:ident
        obtain ⟨$eVar:ident, $hEq:ident, $hNames,*⟩ := $walkNm $iId $stId
        simp only [Compiler.compileAndRun, $hRNm:ident, Compiler.denoteResidual,
                   $sNm:ident, $btlNm:ident]
        rw [$hEq:ident]
        simp only [$oProjNm:ident, $fProjNm:ident, $mProjNm:ident]
        -- The same explicit budget as `prove_reified_chunked`'s final `simp`.
        simp (maxSteps := 4000000)
             [$f:ident, Compiler.compileOutput, Compiler.compileFlop,
              Compiler.compileMemory, $memA:ident, $memB:ident, Compiler.memHeld, Compiler.flopNext_eq,
              $dfNm:ident, $dmNm:ident, $doNm:ident, $hSimp,*]))
    let corNm := mkIdent (base ++ `correct)
    elabCommand (← `(command|
      theorem $corNm : ∀ ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState),
          $f $eId $iId $stId = Compiler.interpretDesign $d $eId $iId $stId := by
        intro $eId:ident $iId:ident $stId:ident
        rw [$eqNm:ident $eId $iId $stId]
        exact Compiler.compileAndRun_correct $d $okNm $eId $iId $stId))
    auditOrThrow (base ++ `correct) "prove_reified_incr"
    logInfo m!"prove_reified_incr: {corNm} proved over {nb} named value(s), \
      {termSlots.length} terminal slot(s), max live cut \
      {(live.map (fun a => a.size)).foldl max 0}"
  | _ => throwUnsupportedSyntax

/-- `audit_axioms <thm>` — FAIL the build unless `<thm>`'s axiom set is within
`d3AllowedAxioms`.

`#print axioms` only prints; a probe that merely printed `sorryAx` would still
exit 0 and could still be read as a pass.  This throws, so the gate line below
it is unreachable unless the audit really held.

The axioms come from the axiom gate's walk (`Projection.AxiomGate.walkAxioms`), not from
`#print axioms`' stored sets, which can miss an axiom behind an imported declaration. -/
syntax (name := auditAxioms) "audit_axioms " ident : command

@[command_elab auditAxioms]
def elabAuditAxioms : CommandElab := fun stx => do
  match stx with
  | `(command| audit_axioms $t:ident) => do
    let cs ← liftCoreM do
      let n ← resolveGlobalConstNoOverload t
      Projection.AxiomGate.walkAxioms n
    let bad := cs.filter fun a => !(d3AllowedAxioms.contains a)
    if bad.isEmpty then
      logInfo m!"audit_axioms: {t} depends on axioms: {cs.toList}"
    else
      throwError "audit_axioms: {t} depends on DISALLOWED axiom(s) {bad.toList}; \
                  allowed: {d3AllowedAxioms}"
  | _ => throwUnsupportedSyntax

/-- `d3_proof_gate <thm>` — audit, and ONLY on success emit the sweep's gate line.

Audit and report are one command on purpose.  Two commands would not do: Lean
keeps elaborating after an error, so a separate `#eval IO.println` would still
print its line when the audit above it had thrown, and the runner would credit
`proof=1` for a theorem resting on `sorryAx`.  Here the print is in the same
elaboration that throws, so it cannot be reached.

The axioms come from the axiom gate's walk (`Projection.AxiomGate.walkAxioms`), as for
`audit_axioms`. -/
syntax (name := d3ProofGate) "d3_proof_gate " ident : command

@[command_elab d3ProofGate]
def elabD3ProofGate : CommandElab := fun stx => do
  match stx with
  | `(command| d3_proof_gate $t:ident) => do
    markPhase "gate_start"
    let (n, cs) ← liftCoreM do
      let n ← resolveGlobalConstNoOverload t
      pure (n, ← Projection.AxiomGate.walkAxioms n)
    markPhase "gate_axioms_collected"
    let bad := cs.filter fun a => !(d3AllowedAxioms.contains a)
    if !bad.isEmpty then
      throwError "d3_proof_gate: {t} depends on DISALLOWED axiom(s) {bad.toList}; \
                  allowed: {d3AllowedAxioms}"
    logInfo m!"D3GATE proof=1 thm={n} axioms={cs.toList}"
    markPhase "gate_done"
  | _ => throwUnsupportedSyntax

end Compiler
