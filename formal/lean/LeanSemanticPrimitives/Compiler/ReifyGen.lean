/-
# `ReifyGen` — the reifier metaprogram (Direction 3, deliverable 1)

`reify_design D as F` runs `compileDesign` on the `DesignCert` constant `D` **at
elaboration time**, then emits

    def F (i : RuntimeInput) (st : RuntimeState) : RuntimeResult := <let-chain>

a straight-line Lean definition with no constructor dispatch and no environment
lookup: the compiled-simulation artifact.

This is where the "per design" of `reify_correct : generated = denoteResidual R`
comes from, and the code makes it concrete.  `compileDesign` is applied to a
VALUE here, obtained with `evalExpr`; the result is folded into `Syntax` and
handed to `elabCommand`, which mutates the environment.  None of that is a
function in the logic, so there is no term the logic could quantify over.
-/
import Lean
import LeanSemanticPrimitives.Compiler.CompileDesignDefs
import LeanSemanticPrimitives.Compiler.FastResidual
import LeanSemanticPrimitives.Compiler.ResidualInc
import LeanSemanticPrimitives.Compiler.ReifyTab

open Lean Elab Command Meta
open Compiler.Residual

/-- DIAGNOSTIC ONLY.  When set, the incremental walk emits, after every step, a
`run_tac` that logs the size of the LOCAL CONTEXT and of the remaining goal.

This exists to answer one question with a measurement rather than a reading of
the generator: the per-step `generalize` lists only the NEW facts, so every
stale `hv{j}`, `hsz{j}`, `hag{j}`, `hagm{j}` and dead `hb{j}_{slot}` stays in
scope for the rest of the walk.  Whether that growth -- rather than the live set
-- is what costs memory is not decidable by inspection.

The tactics are emitted ONLY when the option is already true as the command
elaborates, so a normal proof run carries no extra tactic and the measurement
does not perturb the thing it measures. -/
register_option d3.traceCtx : Bool := {
  defValue := false
  descr    := "D3: log local-context and goal size after each incremental walk step"
}

/-- Path of a file the chunked prover appends a timestamped line to after each
sub-theorem it emits. Empty (the default) writes nothing.

A proof killed by the memory guard is SIGKILLed, so its log is empty and says
nothing about which theorem it reached. The prover is a command elaborator, so
it can write this itself -- no generated `#eval`, and the line is on disk
before the next theorem starts. -/
register_option d3.proofPhase : String := {
  defValue := ""
  descr    := "D3: append chunked-prover progress to this file (empty = off)"
}

/-- Segment size for the incremental walk.  0 (the default) keeps the single
monolithic walk; `n > 0` emits the walk as segment theorems of at most `n`
bindings each, composed through `Compiler.runBindings_append`.

Registered here, not in ReifyProof, for the same reason as `d3.traceCtx`: a
certificate carrying `set_option d3.segment` is copied into BOTH probes, and the
simulation probe does not import ReifyProof. -/
register_option d3.segment : Nat := {
  defValue := 0
  descr    := "D3: emit the incremental walk in segments of this many bindings (0 = one walk)"
}

namespace Compiler

/-- A flop's old value, `st.flops[j]?`, as ONE function (finding AL). The
generated models read every flop's old value; written as `st.flops[j]?`, each
read is its own `GetElem?` instance problem, 100 to 500 ms each with the D3
imports and growing with their number (500 reads: 97 s of instance search;
l2_cache_tag_stage's 2,087 flops: the model did not finish in 3 h). A call to
this function needs no instance search where it is used. Reducible, so a proof
sees `st.flops[j]?` through it. -/
@[reducible] def flopAt (st : RuntimeState) (j : Nat) : Option BV := st.flops[j]?

/-- A memory's held image, `(st.mems[k]?).getD (fun _ => mk_bv 0 0)`, as one
function, for the same reason. -/
@[reducible] def memAt (st : RuntimeState) (k : Nat) : Int → BV :=
  (st.mems[k]?).getD (fun _ => mk_bv 0 0)

/-- Append one timestamped progress line, if `d3.proofPhase` names a file.
Written by the elaborator itself and closed immediately, so it survives the
SIGKILL that leaves the probe's own log empty. -/
def markPhase (msg : String) : CommandElabM Unit := do
  let path : String := (← getOptions).get `d3.proofPhase ""
  if path.isEmpty then return
  let t ← IO.monoMsNow
  IO.FS.withFile path IO.FS.Mode.append fun h => h.putStrLn s!"{msg} t={t}"

/-! ## Literals of the residual program

The optimized program's sources and roots are not the certificate's, so a model of it reads them
from literals the reifier adds. -/

deriving instance ToExpr for ValueType
deriving instance ToExpr for SourceDesc
deriving instance ToExpr for ResidualExpr
deriving instance ToExpr for ResidualBinding
deriving instance ToExpr for ResidualOutput
deriving instance ToExpr for ResidualFlopUpdate
deriving instance ToExpr for MemCommit
deriving instance ToExpr for ResidualMemoryUpdate
deriving instance ToExpr for ResidualProgram
deriving instance ToExpr for ResidualOpt.Just
deriving instance ToExpr for ResidualOpt.OptCert

/-- Add `nm : ty := val` (a literal), compiled, so the model can read it, with its equation
lemmas enabled, so `simp [nm]` can unfold it. -/
def addLiteralDef (nm : Name) (ty val : Expr) : CommandElabM Unit :=
  liftCoreM do
    addAndCompile <| .defnDecl
      { name := nm, levelParams := [], type := ty, value := val,
        hints := ReducibilityHints.abbrev, safety := DefinitionSafety.safe }
    enableRealizationsForConst nm

/-- Add `nm : Array α` holding `xs`, as LIST pieces of at most `piece` elements
(`nm.lit0`, `nm.lit1`, ...) and `nm := (nm.lit0 ++ (nm.lit1 ++ ...)).toArray`: no single term
(for the elaborator, the kernel or the code generator) holds every element of a large array. -/
def addLiteralArray {α : Type} [ToExpr α] (nm : Name) (xs : Array α) (piece : Nat := 256) :
    CommandElabM Unit := do
  let ty := toTypeExpr α
  let listTy := mkApp (mkConst ``List [Level.zero]) ty
  let n := (xs.size + piece - 1) / piece
  let pieceNm : Nat → Name := fun k => nm ++ Name.mkSimple s!"lit{k}"
  for k in [0 : n] do
    addLiteralDef (pieceNm k) listTy (toExpr (xs.extract (k * piece) ((k + 1) * piece)).toList)
  let nil := mkApp (mkConst ``List.nil [Level.zero]) ty
  let mut body := if n == 0 then nil else mkConst (pieceNm (n - 1))
  for j in [1 : n] do
    let k := n - 1 - j
    body := mkAppN (mkConst ``HAppend.hAppend [Level.zero, Level.zero, Level.zero])
      #[listTy, listTy, listTy, mkApp2 (mkConst ``instHAppendOfAppend [Level.zero]) listTy
          (mkApp (mkConst ``List.instAppend [Level.zero]) ty), mkConst (pieceNm k), body]
  addLiteralDef nm (mkApp (mkConst ``Array [Level.zero]) ty)
    (mkApp2 (mkConst ``List.toArray [Level.zero]) ty body)


/-- A memory WITH a commit table (DCERT3, decision #9), in a generated model:
`Compiler.memPick` over the table's images, `img` writing one image slot.
A memory without one keeps each generator's own one-domain term, so a design
with no table reifies to exactly the term it did before. -/
def memPickSyntax (eId : Term) (mu : ResidualMemoryUpdate) (all held : Term)
    (img : Nat → MetaM Term) : MetaM Term := do
  let cs ← mu.commits.mapM fun c =>
    `(({ mask := $(quote c.mask), nextImg := $(quote c.nextImg) } : Compiler.MemCommit))
  let ents ← mu.commits.toList.mapM fun c => do
    `((({ mask := $(quote c.mask), nextImg := $(quote c.nextImg) } : Compiler.MemCommit),
        $(← img c.nextImg)))
  `(Compiler.memPick $(quote mu.clock) #[$cs,*] $eId $all [$(ents.toArray),*] $held)

/-- Slot `sl` names a source (`s<sl>`) or an earlier binding (`v<sl-nsrc>`). -/
private def slotIdent (nsrc sl : Nat) : Ident :=
  mkIdent (Name.mkSimple (if sl < nsrc then s!"s{sl}" else s!"v{sl - nsrc}"))

private def refList (nsrc : Nat) (rs : Array ResidualRef) : MetaM Term := do
  let args : Array Term := rs.map fun r => (slotIdent nsrc r : Term)
  `([$args,*])

/-- `Int` has no `Quote` instance, so a reset value must be spelled out. -/
private def quoteInt (z : Int) : MetaM Term :=
  if z < 0 then `(-(Int.ofNat $(quote z.natAbs))) else `(Int.ofNat $(quote z.toNat))

/-- One binding's right-hand side, as an application of the value-level
function that `denoteExpr` would have dispatched to.  Every constructor is
covered; a missing one would silently fall through, so the match is total. -/
private def rhsSyntax (nsrc : Nat) : ResidualExpr → MetaM Term
  | .rsum w n a     => do `(rsumV $(quote w) $(quote n) $(← refList nsrc a))
  | .rmult w a      => do `(rmultV $(quote w) $(← refList nsrc a))
  | .rand w a       => do `(randV $(quote w) $(← refList nsrc a))
  | .rorBits w a    => do `(rorBitsV $(quote w) $(← refList nsrc a))
  | .rxor w a       => do `(rxorV $(quote w) $(← refList nsrc a))
  | .rredOr w a     => do `(rredOrV $(quote w) $(← refList nsrc a))
  | .req w a        => do `(reqV $(quote w) $(← refList nsrc a))
  | .rshl w a       => do `(rshlV $(quote w) $(← refList nsrc a))
  | .rmuxN w a      => do `(rmuxNV $(quote w) $(← refList nsrc a))
  | .rnot w a       => do `(rnotV $(quote w) $(slotIdent nsrc a))
  | .rult w a b     => do `(rultV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc b))
  | .rugt w a b     => do `(rugtV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc b))
  | .rslt w a b     => do `(rsltV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc b))
  | .rsgt w a b     => do `(rsgtV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc b))
  | .rsra w a b     => do `(rsraV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc b))
  | .rsext w a m    => do `(rsextV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc m))
  | .rgetMask w a m => do `(rgetMaskV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc m))
  | .rudiv w a b    => do `(rudivV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc b))
  | .rsdiv w a b    => do `(rsdivV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc b))
  | .rsetMask w a m v => do
      `(rsetMaskV $(quote w) $(slotIdent nsrc a) $(slotIdent nsrc m) $(slotIdent nsrc v))
  | .rmux w s f t   => do
      `(rmuxV $(quote w) $(slotIdent nsrc s) $(slotIdent nsrc f) $(slotIdent nsrc t))
  | .rmemRead w m a e => do
      `(rmemReadV $(quote w) $(slotIdent nsrc m) $(slotIdent nsrc a) $(slotIdent nsrc e))
  | .rmemWrite m a d e => do
      `(rmemWriteV $(slotIdent nsrc m) $(slotIdent nsrc a) $(slotIdent nsrc d)
         $(slotIdent nsrc e))
  | .rmemWriteBE w bw m a d be => do
      `(rmemWriteBEV $(quote w) $(slotIdent nsrc m) $(slotIdent nsrc a) $(slotIdent nsrc d)
         $(slotIdent nsrc be) $(quote bw))
  | .rmemLoad w n m b e => do
      `(rmemLoadV $(quote w) $(quote n) $(slotIdent nsrc m) $(slotIdent nsrc b) $(slotIdent nsrc e))
  | .rmemToBus w n m => do `(rmemToBusV $(quote w) $(quote n) $(slotIdent nsrc m))

--------------------------------------------------------------------------------
-- The NAMED fast model
--
-- `reify_design` emits one straight-line `let` chain.  The named model instead
-- emits one definition per binding, each referring to its predecessors BY NAME,
-- and a function built from those names.
--
-- It lives HERE, in the Mathlib-free layer, because both probes must be able to
-- emit it: the SIMULATION probe runs the model and the PROOF probe proves it,
-- and if each emitted its own the proof would be about a different function from
-- the one that ran.  One reifier, two consumers.
--------------------------------------------------------------------------------

namespace NamedModel

/-- The VALUE-level right-hand side of a binding, written against named earlier
values rather than an environment lookup.

A source slot `j` becomes `refBV e0 j` (or `refMem e0 j`), and a produced slot
becomes `<F>.val<k> e0` -- a NAME, not the value's expansion.  That is the whole
point: inlining instead would duplicate a re-read binding at every consumer, so a
diamond's value tree grows with the graph's reconvergence rather than its size.

The positional memory/bit-vector split comes from `exprRefsTyped`'s rule, applied
per constructor here. -/
def valRef (base : Name) (nsrc : Nat) (loc : Bool) (isMem : Bool)
    (r : ResidualRef) : MetaM Term :=
  if r < nsrc then
    let e0 := mkIdent (Name.mkSimple "e0")
    if isMem then `(refMem $e0 $(quote r)) else `(refBV $e0 $(quote r))
  else if loc then
    -- SHARED form: the operand is a local the let-chain already bound, so it
    -- is evaluated once however many consumers read it. The `val{k} e0` call
    -- below is the other form, where every consumer re-evaluates the cone.
    pure (mkIdent (Name.mkSimple s!"v{r - nsrc}"))
  else
    let nm := mkIdent (base ++ Name.mkSimple s!"val{r - nsrc}")
    let e0 := mkIdent (Name.mkSimple "e0")
    `($nm $e0)

/-- The operand renderer is a PARAMETER, so one match over `ResidualExpr`
serves every form: named calls, let-bound locals, and -- for the chunk
functions -- plain reads from the environment as it stands at that binding.

The match stays total over `ResidualExpr`, so a constructor added later is a
compile error here rather than a silent gap inside a generated proof. -/
private def refsOf (ref : Bool → ResidualRef → MetaM Term)
    (rs : Array ResidualRef) : MetaM Term := do
  let args ← rs.mapM (ref false)
  `([$args,*])

private def valSyntaxG (ref : Bool → ResidualRef → MetaM Term) :
    ResidualExpr → MetaM Term
  | .rsum w n a     => do `(Residual.rsumV $(quote w) $(quote n) $(← refsOf ref a))
  | .rmult w a      => do `(Residual.rmultV $(quote w) $(← refsOf ref a))
  | .rand w a       => do `(Residual.randV $(quote w) $(← refsOf ref a))
  | .rorBits w a    => do `(Residual.rorBitsV $(quote w) $(← refsOf ref a))
  | .rxor w a       => do `(Residual.rxorV $(quote w) $(← refsOf ref a))
  | .rredOr w a     => do `(Residual.rredOrV $(quote w) $(← refsOf ref a))
  | .req w a        => do `(Residual.reqV $(quote w) $(← refsOf ref a))
  | .rshl w a       => do `(Residual.rshlV $(quote w) $(← refsOf ref a))
  | .rmuxN w a      => do `(Residual.rmuxNV $(quote w) $(← refsOf ref a))
  | .rnot w a       => do `(Residual.rnotV $(quote w) $(← ref false a))
  | .rult w a b     => do `(Residual.rultV $(quote w) $(← ref false a) $(← ref false b))
  | .rugt w a b     => do `(Residual.rugtV $(quote w) $(← ref false a) $(← ref false b))
  | .rslt w a b     => do `(Residual.rsltV $(quote w) $(← ref false a) $(← ref false b))
  | .rsgt w a b     => do `(Residual.rsgtV $(quote w) $(← ref false a) $(← ref false b))
  | .rsra w a b     => do `(Residual.rsraV $(quote w) $(← ref false a) $(← ref false b))
  | .rsext w a m    => do `(Residual.rsextV $(quote w) $(← ref false a) $(← ref false m))
  | .rgetMask w a m => do `(Residual.rgetMaskV $(quote w) $(← ref false a) $(← ref false m))
  | .rudiv w a b    => do `(Residual.rudivV $(quote w) $(← ref false a) $(← ref false b))
  | .rsdiv w a b    => do `(Residual.rsdivV $(quote w) $(← ref false a) $(← ref false b))
  | .rsetMask w a m v => do
      `(Residual.rsetMaskV $(quote w) $(← ref false a) $(← ref false m) $(← ref false v))
  | .rmux w s f t   => do
      `(Residual.rmuxV $(quote w) $(← ref false s) $(← ref false f)
         $(← ref false t))
  | .rmemRead w m a e => do
      `(Residual.rmemReadV $(quote w) $(← ref true m) $(← ref false a)
         $(← ref false e))
  | .rmemWrite m a d e => do
      `(Residual.rmemWriteV $(← ref true m) $(← ref false a)
         $(← ref false d) $(← ref false e))
  | .rmemWriteBE w bw m a d be => do
      `(Residual.rmemWriteBEV $(quote w) $(← ref true m) $(← ref false a)
         $(← ref false d) $(← ref false be) $(quote bw))
  | .rmemLoad w n m b e => do
      `(Residual.rmemLoadV $(quote w) $(quote n) $(← ref true m) $(← ref false b)
         $(← ref false e))
  | .rmemToBus w n m => do `(Residual.rmemToBusV $(quote w) $(quote n) $(← ref true m))

/-- Named-call form. -/
def valSyntax (base : Name) (nsrc : Nat) (loc : Bool) : ResidualExpr → MetaM Term :=
  valSyntaxG (fun isMem r => valRef base nsrc loc isMem r)

/-- CHUNK form: every operand, source or produced, is a read from the
environment as it stands at that binding. A chunk threads a real `SlotEnv`, so
there is nothing else for an operand to be. -/
def valSyntaxEnv (envId : Term) : ResidualExpr → MetaM Term :=
  valSyntaxG (fun isMem r =>
    let rbv := mkIdent ``Compiler.refBV
    let rmm := mkIdent ``Compiler.refMem
    if isMem then `($rmm $envId $(quote r)) else `($rbv $envId $(quote r)))

/-- TABLE form (`tables`): `valSyntaxEnv` with memories as vc's tables. Every operand is
read from the environment as it stands (`tvBV`, `tvMem`: `refBVF`, `refMemF` as calls); a memory
operator is its table form (`ReifyTab`: `rmemReadF`, `rmemWriteF`, ...), which is `denoteExprF`'s
case. -/
def valSyntaxEnvF (envId : Term) (e : ResidualExpr) : MetaM Term := do
  let rbv := mkIdent ``Compiler.ResidualFlat.tvBV
  let rmm := mkIdent ``Compiler.ResidualFlat.tvMem
  let bv  : ResidualRef → MetaM Term := fun r => `($rbv $envId $(quote r))
  let mem : ResidualRef → MetaM Term := fun r => `($rmm $envId $(quote r))
  match e with
  | .rmemRead w m a en => do
      `($(mkIdent ``Compiler.ResidualFlat.rmemReadF) $(quote w) $(← mem m) $(← bv a) $(← bv en))
  | .rmemWrite m a d en => do
      `($(mkIdent ``Compiler.ResidualFlat.rmemWriteF) $(← mem m) $(← bv a) $(← bv d) $(← bv en))
  | .rmemWriteBE w bw m a d be => do
      `($(mkIdent ``Compiler.ResidualFlat.rmemWriteBEF) $(quote w) $(← mem m) $(← bv a) $(← bv d)
         $(← bv be) $(quote bw))
  | .rmemLoad w n m b en => do
      `($(mkIdent ``Compiler.ResidualFlat.rmemLoadF) $(quote w) $(quote n) $(← mem m) $(← bv b)
         $(← bv en))
  | .rmemToBus w n m => do
      `($(mkIdent ``Compiler.ResidualFlat.rmemToBusF) $(quote w) $(quote n) $(← mem m))
  | e => valSyntaxG (fun _ r => bv r) e

/-- How a slot is written in terms of the named values, at an EXPLICIT
environment rather than the `e0` the value definitions bind, with the same
`isMem` discipline `valRef` uses for binding operands.

The definitions are parameterised over `e0`; a theorem statement about a
particular `i`/`st` has to apply them to that design's actual source
environment, or the term mentions a variable the statement never bound.

A produced slot carries its type in its named value -- a memory-valued binding's
`val` is already `Int → BV` -- so the produced case needs no flag. A SOURCE slot
does: `valRefAt` always reads one with `refBV`, which is right for a data or
control operand and WRONG for a memory next-image that names an unchanged source
image. That certificate is legal (a design may declare a memory it never writes)
and would have produced a `BV` field where `Int → BV` is required. -/
def valRefAtTyped (base : Name) (nsrc : Nat) (isMem : Bool) (r : ResidualRef)
    (env : Term) : MetaM Term :=
  if r < nsrc then
    (if isMem then `(refMem $env $(quote r)) else `(refBV $env $(quote r)))
  else
    let nm := mkIdent (base ++ Name.mkSimple s!"val{r - nsrc}")
    `($nm $env)

/-- The bit-vector case: outputs and flop operands, which are never memory. -/
def valRefAt (base : Name) (nsrc : Nat) (r : ResidualRef) (env : Term) : MetaM Term :=
  valRefAtTyped base nsrc false r env

end NamedModel

open NamedModel in
/-- `reify_design_named <designCert> as <name>` — the named model.

Emits `<F>.val0 .. <F>.valN`, one per binding, and `<F>` built from them.
Opt-in: `reify_design` is unchanged and remains the default everywhere.

Covers outputs, flop next-state and memory next-images. -/
syntax (name := reifyDesignNamed) "reify_design_named " ident " as " ident : command

@[command_elab reifyDesignNamed]
def elabReifyDesignNamed : CommandElab := fun stx => do
  match stx with
  | `(command| reify_design_named $d:ident as $f:ident) => do
    let R ← liftTermElabM do
      let dExpr ← Term.elabTerm d none
      let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
      match compileDesign cert with
      | .error _ => throwError "reify_design_named: compileDesign refused {d}"
      | .ok R    => pure R
    let nsrc := R.sources.size
    let base := f.getId
    let e0   := mkIdent (Name.mkSimple "e0")
    let iId  := mkIdent (Name.mkSimple "i")
    let stId := mkIdent (Name.mkSimple "st")
    let eId  := mkIdent (Name.mkSimple "e")
    for k in [0 : R.bindings.size] do
      let b   := R.bindings[k]!
      let nm  := mkIdent (base ++ Name.mkSimple s!"val{k}")
      let rhs ← liftTermElabM (NamedModel.valSyntax base nsrc false b.rhs)
      match b.ty with
      | .bv _    => elabCommand (← `(command| def $nm ($e0 : Compiler.SlotEnv) : BV := $rhs))
      | .mem _ _ => elabCommand (← `(command| def $nm ($e0 : Compiler.SlotEnv) : Int → BV := $rhs))
    let envT ← liftTermElabM `(Compiler.sourceEnvArr ($d).sources $iId $stId)
    let outs : Array Term ← R.outputs.mapM fun o => do
      let v ← liftTermElabM (NamedModel.valRefAt base nsrc o.slot envT)
      `(bv_resize $(quote o.width) $v)
    let flops : Array Term ← (Array.ofFn (n := R.flopUpdates.size) (fun j => j.val)).mapM
      fun j => do
        let fu := R.flopUpdates[j]!
        let din ← liftTermElabM (NamedModel.valRefAt base nsrc fu.din envT)
        let en ← liftTermElabM (match fu.enable with
          | none   => `(none)
          | some e => do `(some $(← NamedModel.valRefAt base nsrc e envT)))
        let rp ← liftTermElabM (match fu.resetPin with
          | none   => `(none)
          | some r => do `(some $(← NamedModel.valRefAt base nsrc r envT)))
        let rvq ← liftTermElabM (if fu.resetValue < 0
          then `(-(Int.ofNat $(quote fu.resetValue.natAbs)))
          else `(Int.ofNat $(quote fu.resetValue.toNat)))
        let ral := if fu.resetActiveLow then mkIdent ``true else mkIdent ``false
        -- THE EDGE AND asyncReset ARE EMITTED, not defaulted. Building ReifyGen
        -- only typechecks the GENERATOR; the terms it writes are checked when a
        -- design is reified, and a clockless application has type
        -- `Bool -> Bool -> BV` where `BV` is required.
        let aRl := if fu.asyncReset then mkIdent ``true else mkIdent ``false
        `(Compiler.flopNextV $(quote fu.width) $din $en $rp $rvq $ral
            ($(mkIdent ``Compiler.flopAt) $stId $(quote j))
            (Compiler.fires $eId $(quote fu.clock)) $aRl)
    -- A memory next-image is just the value at the update's `nextImg` slot, and
    -- that slot's named value already has type `Int → BV` because the binding
    -- that produced it is memory-valued. No separate machinery is needed here.
    -- A MEMORY HOLDS ON A QUIET DOMAIN. `denoteResidual` commits only when
    -- `fires e m.clock`; the generated model committed unconditionally, which
    -- is wrong for every step in which that memory's clock does not fire.
    -- …or, with an ASYNCHRONOUS whole-array reset (`asyncImg`, decision #2),
    -- keeps the image with the reset applied (`memHeld`).
    let mems : Array Term ← R.memoryUpdates.mapIdxM fun k mu => do
      let t ← liftTermElabM (NamedModel.valRefAtTyped base nsrc true mu.nextImg envT)
      let held ← match mu.asyncImg with
        | some a => liftTermElabM (NamedModel.valRefAtTyped base nsrc true a envT)
        | none   => `($(mkIdent ``Compiler.memAt) $stId $(quote k))
      if mu.commits.isEmpty then
        liftTermElabM `(if Compiler.fires $eId $(quote mu.clock) then $t else $held)
      else
        liftTermElabM (memPickSyntax eId mu t held
          (fun r => NamedModel.valRefAtTyped base nsrc true r envT))
    elabCommand (← `(command|
      def $f ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState) :
          Compiler.RuntimeResult :=
        { outputs := #[$outs,*],
          nextState := { flops := #[$flops,*], mems := #[$mems,*] } }))
    -- EXACTLY the shape `reify_design` reports: the sweep's gate parser reads
    -- this line for the `compile` and `reify` gates and cross-checks the two
    -- counts against the probe's own shape line. A different wording here reads
    -- as "the reifier never ran".
    logInfo m!"reify_design_named: {f} emitted, {nsrc} sources, \
      {R.bindings.size} bindings"
  | _ => throwUnsupportedSyntax

/-- `reify_design_chunked <designCert> as <name> [size <n>] [opt] [tables]` — OPT-IN.

Emits the model as BOUNDED CHUNKS: each chunk is a `SlotEnv → SlotEnv` that
pushes at most `n` bindings (default 32), reading every operand from the
environment as it stands at that binding, and computing each value with the
fast value-level op rather than through `denoteExpr`.

Two properties follow, and they are the reason for this shape rather than one
let-chain. Each binding is computed ONCE per sample, as in `reify_design_shared`.
And each chunk carries a SEPARATE obligation `chunk_j e = runBindings seg_j e`
for an arbitrary `e`, so no single proof goal grows with the design -- which is
what a monolithic chain cannot promise, and what `prove_reified_chunked`
composes with `Compiler.runBindings_append`.

With `opt`, the model is of the program vc runs: `compileDesign`'s, after the proved optimizer
(`ResidualOpt.optimizeWith`: constants folded and shared, copies and repeated expressions read
from one slot, unread code and sources dropped). Its sources and roots are literals
(`emitProgLiterals`), and its next state is `stepOfEnv`'s (`emitChunkedModelProg`).
`prove_reified_chunked … opt` proves it. When the checker refuses the optimizer's certificate,
the model is the unoptimized one, as vc then runs.

With `tables`, the model keeps every memory as vc's table (`ReifyTab`): its chunks are
`SlotEnvF → SlotEnvF` (`valSyntaxEnvF`), it steps a `RuntimeStateF`, and its next state is
`stepOfEnvF`'s. A write updates one word of its table instead of putting a function in front of
the image. Without `opt`, its sources and roots are the certificate's (`emitCertRoots`).
`prove_reified_chunked … tables` proves it. -/
syntax (name := reifyDesignChunked) "reify_design_chunked " ident " as " ident
  (" size " num)? (&" opt")? (&" tables")? : command

/-- Emit `<base>.chunk{j}` for `j` in `[lo, hi)`, and nothing else.

Split out of `reify_design_chunked` so the SAME emission can be driven over a
sub-range into a separate module. The chunk bodies do not depend on each other
-- each is `SlotEnv → SlotEnv` over its own slice -- so a range is meaningful
and the union over a tiling is exactly what the whole-design call emits. -/
def emitChunkDefs (R : ResidualProgram) (base : Name) (csize lo hi : Nat) (tables : Bool := false) :
    CommandElabM Unit := do
  let nb    := R.bindings.size
  let bnd   : Nat → Nat := fun j => min (j * csize) nb
  let chkNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}")
  let envNm : Nat → Ident := fun j => mkIdent (Name.mkSimple s!"e{j}")
  for j in [lo : hi] do
    let lo' := bnd j
    let hi' := bnd (j+1)
    let mut body : Term ← `($(envNm (hi' - lo')):ident)
    for t in [0 : hi' - lo'] do
      let idx := hi' - 1 - t
      let pos := idx - lo'
      let b := R.bindings[idx]!
      let isMem := match b.ty with | .mem _ _ => true | .bv _ => false
      let cur ← liftTermElabM `($(envNm pos):ident)
      let rhs ← liftTermElabM (if tables then NamedModel.valSyntaxEnvF cur b.rhs
                               else NamedModel.valSyntaxEnv cur b.rhs)
      -- `mkIdent` on a RESOLVED constant: writing `Compiler.CertVal.bv`
      -- inside the quotation picks up a macro scope and reaches the probe as
      -- `Compiler.CertVal.bv✝`, which resolves to nothing there.
      let cbv  := mkIdent (if tables then ``ResidualFlat.FVal.bv else ``CertVal.bv)
      let cmem := mkIdent (if tables then ``ResidualFlat.FVal.mem else ``CertVal.mem)
      let v ← liftTermElabM (if isMem then `($cmem $rhs) else `($cbv $rhs))
      body ← `(let $(envNm (pos+1)):ident := ($(envNm pos):ident).push $v
               $body)
    if tables then
      elabCommand (← `(command|
        def $(chkNm j) ($(envNm 0) : Compiler.ResidualFlat.SlotEnvF) :
            Compiler.ResidualFlat.SlotEnvF := $body))
    else
      elabCommand (← `(command|
        def $(chkNm j) ($(envNm 0) : Compiler.SlotEnv) : Compiler.SlotEnv := $body))

/-- Emit the model `<f>` itself: source env, the chunks in order, then the
roots read off the final environment exactly as `denoteResidual` reads them.

Requires `<f>.chunk{j}` for every `j < nseg` to be IN SCOPE -- emitted here or
imported. Split out of `reify_design_chunked` so a composition can build the
model over chunk functions that live in other modules. -/
def emitChunkedModel (R : ResidualProgram) (d f : Ident) (csize : Nat) :
    CommandElabM Unit := do
  let nb    := R.bindings.size
  let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
  let base  := f.getId
  let iId   := mkIdent (Name.mkSimple "i")
  let stId  := mkIdent (Name.mkSimple "st")
  let eId   := mkIdent (Name.mkSimple "e")
  let chkNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}")
  let fin := mkIdent (Name.mkSimple s!"c{nseg}")
  let rootRef : Bool → Nat → MetaM Term := fun isMem r =>
    if isMem then `(Compiler.refMem $fin $(quote r)) else `(Compiler.refBV $fin $(quote r))
  let outs : Array Term ← R.outputs.mapM fun o => do
    `(bv_resize $(quote o.width) $(← liftTermElabM (rootRef false o.slot)))
  let flops : Array Term ← (Array.ofFn (n := R.flopUpdates.size) (fun j => j.val)).mapM
    fun j => do
      let fu := R.flopUpdates[j]!
      let din ← liftTermElabM (rootRef false fu.din)
      let en ← liftTermElabM (match fu.enable with
        | none => `(none) | some e => do `(some $(← rootRef false e)))
      let rp ← liftTermElabM (match fu.resetPin with
        | none => `(none) | some r => do `(some $(← rootRef false r)))
      let rvq ← liftTermElabM (if fu.resetValue < 0
        then `(-(Int.ofNat $(quote fu.resetValue.natAbs)))
        else `(Int.ofNat $(quote fu.resetValue.toNat)))
      let ral := if fu.resetActiveLow then mkIdent ``true else mkIdent ``false
      let aRl := if fu.asyncReset then mkIdent ``true else mkIdent ``false
      `(Compiler.flopNextV $(quote fu.width) $din $en $rp $rvq $ral
          ($(mkIdent ``Compiler.flopAt) $stId $(quote j))
          (Compiler.fires $eId $(quote fu.clock)) $aRl)
  let mems : Array Term ← R.memoryUpdates.mapIdxM fun k mu => do
    let t ← liftTermElabM (rootRef true mu.nextImg)
    let held ← match mu.asyncImg with
      | some a => liftTermElabM (rootRef true a)
      | none   => `($(mkIdent ``Compiler.memAt) $stId $(quote k))
    if mu.commits.isEmpty then
      liftTermElabM `(if Compiler.fires $eId $(quote mu.clock) then $t else $held)
    else
      liftTermElabM (memPickSyntax eId mu t held (rootRef true))
  let mut mbody ← `({ outputs := #[$outs,*],
                      nextState := { flops := #[$flops,*], mems := #[$mems,*] } })
  for t in [0 : nseg] do
    let j := nseg - 1 - t
    let cj := mkIdent (Name.mkSimple s!"c{j+1}")
    let pj := mkIdent (Name.mkSimple s!"c{j}")
    mbody ← `(let $cj:ident := $(chkNm j) $pj
              $mbody)
  let c0 := mkIdent (Name.mkSimple "c0")
  let full ← `(let $c0:ident : Compiler.SlotEnv :=
                 Compiler.sourceEnvArr ($d).sources $iId $stId
               $mbody)
  elabCommand (← `(command|
    def $f ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
        ($stId : Compiler.RuntimeState) :
        Compiler.RuntimeResult := $full))

/-- The model of a program whose sources and roots are given as terms (`reify_design_chunked …
opt`: the optimized program's sources are not the certificate's; `… tables`): the sources read
from `srcs`, the chunks `<f>.chunk{j}` in order, then the outputs and the next state by
`stepOfEnv roots` on the final environment, which reads only `roots`' outputs, flop updates and
memory updates (`ResidualInc.stepOfEnv_eq_fast` makes compiled code store each next image as the
function its slot holds, not a closure over the environment); with `tables`, `sourceEnvF` and
`stepOfEnvF` on vc's tables (`ReifyTab`). -/
def emitChunkedModelProg (nb : Nat) (f : Ident) (csize : Nat) (srcs roots : Term)
    (tables : Bool := false) : CommandElabM Unit := do
  let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
  let base  := f.getId
  let iId   := mkIdent (Name.mkSimple "i")
  let stId  := mkIdent (Name.mkSimple "st")
  let eId   := mkIdent (Name.mkSimple "e")
  let chkNm : Nat → Ident := fun j => mkIdent (base ++ Name.mkSimple s!"chunk{j}")
  let fin := mkIdent (Name.mkSimple s!"c{nseg}")
  let mut mbody ← if tables then `($(mkIdent ``ResidualFlat.stepOfEnvF) $roots $fin $eId $stId)
    else `($(mkIdent ``ResidualInc.stepOfEnv) $roots $fin $eId $stId)
  for t in [0 : nseg] do
    let j := nseg - 1 - t
    let cj := mkIdent (Name.mkSimple s!"c{j+1}")
    let pj := mkIdent (Name.mkSimple s!"c{j}")
    mbody ← `(let $cj:ident := $(chkNm j) $pj
              $mbody)
  let c0 := mkIdent (Name.mkSimple "c0")
  if tables then
    let full ← `(let $c0:ident : Compiler.ResidualFlat.SlotEnvF :=
                   $(mkIdent ``ResidualFlat.sourceEnvF) $srcs $iId $stId
                 $mbody)
    elabCommand (← `(command|
      def $f ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.ResidualFlat.RuntimeStateF) :
          Array BV × Compiler.ResidualFlat.RuntimeStateF := $full))
  else
    let full ← `(let $c0:ident : Compiler.SlotEnv := Compiler.sourceEnvArr $srcs $iId $stId
                 $mbody)
    elabCommand (← `(command|
      def $f ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState) :
          Compiler.RuntimeResult := $full))

/-- The optimized program's literals, for `reify_design_chunked … opt` and its prover: its
sources `<f>.srcs`, outputs `<f>.outs`, flop updates `<f>.flops` and memory updates `<f>.mems`
(`addLiteralArray`), and `<f>.roots`, the program with those roots and no sources or bindings. -/
def emitProgLiterals (R : ResidualProgram) (f : Ident) : CommandElabM Unit := do
  let base := f.getId
  addLiteralArray (base ++ `srcs) R.sources
  addLiteralArray (base ++ `outs) R.outputs
  addLiteralArray (base ++ `flops) R.flopUpdates
  addLiteralArray (base ++ `mems) R.memoryUpdates
  let outsId  := mkIdent (base ++ `outs)
  let flopsId := mkIdent (base ++ `flops)
  let memsId  := mkIdent (base ++ `mems)
  elabCommand (← `(command|
    def $(mkIdent (base ++ `roots)) : Compiler.ResidualProgram :=
      { sources := #[], bindings := #[], outputs := $outsId, flopUpdates := $flopsId,
        memoryUpdates := $memsId }))

/-- The compiled program's roots, from the certificate: `<f>.roots` is the program with
`compileDesign`'s outputs, flop updates and memory updates (`compileOutput`, `compileFlop`,
`compileMemory` over the certificate's) and no sources or bindings. -/
def emitCertRoots (d f : Ident) : CommandElabM Unit := do
  elabCommand (← `(command|
    def $(mkIdent (f.getId ++ `roots)) : Compiler.ResidualProgram :=
      { sources := #[], bindings := #[], outputs := ($d).outputs.map Compiler.compileOutput,
        flopUpdates := ($d).flops.map Compiler.compileFlop,
        memoryUpdates := ($d).memories.map Compiler.compileMemory }))

/-- `compileDesign` on the certificate an identifier names, or an error. -/
def residualOf (who : String) (d : Ident) : CommandElabM ResidualProgram :=
  liftTermElabM do
    let dExpr ← Term.elabTerm d none
    let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
    match compileDesign cert with
    | .error _ => throwError "{who}: compileDesign refused {d}"
    | .ok R    => pure R

@[command_elab reifyDesignChunked]
def elabReifyDesignChunked : CommandElab := fun stx => do
  match stx with
  | `(command| reify_design_chunked $d:ident as $f:ident $[size $sz]? $[opt%$o]? $[tables%$tb]?) => do
    let R ← residualOf "reify_design_chunked" d
    markPhase "reify_compiled"
    let csize := match sz with | some k => max 1 k.getNat | none => 32
    let tables := tb.isSome
    -- the program vc runs: the proved optimizer's (`ResidualOpt.optimizeWith`), or the
    -- compiled program itself when the checker refuses the optimizer's certificate
    let (R', ok) := if o.isSome then ResidualOpt.optimizeWith R else (R, false)
    if o.isSome && !ok then
      logInfo m!"reify_design_chunked: the checker refused the optimizer's certificate for \
        {d}; {f} is emitted from the compiled program, unoptimized (as vc runs it)"
    if ok then
      let nb' := R'.bindings.size
      let nseg' := if nb' == 0 then 1 else (nb' + csize - 1) / csize
      emitProgLiterals R' f
      emitChunkDefs R' f.getId csize 0 nseg' tables
      markPhase "reify_chunks_emitted"
      emitChunkedModelProg nb' f csize (mkIdent (f.getId ++ `srcs)) (mkIdent (f.getId ++ `roots))
        tables
      markPhase "reify_model_emitted"
      logInfo m!"reify_design_chunked: {f} emitted from the optimized program\
        {if tables then ", memories as tables" else ""}, sources {R.sources.size} -> \
        {R'.sources.size}, bindings {R.bindings.size} -> {nb'}, {nseg'} chunk(s) of at most {csize}"
      return
    if tables then
      -- the compiled program, its sources and roots read from the certificate (`emitCertRoots`),
      -- as `prove_reified_chunked … tables` relates them to `compileDesign`'s, chunk by chunk
      let nb := R.bindings.size
      let nseg := if nb == 0 then 1 else (nb + csize - 1) / csize
      emitCertRoots d f
      emitChunkDefs R f.getId csize 0 nseg true
      markPhase "reify_chunks_emitted"
      emitChunkedModelProg nb f csize (← `(($d).sources)) (mkIdent (f.getId ++ `roots)) true
      markPhase "reify_model_emitted"
      logInfo m!"reify_design_chunked: {f} emitted, memories as tables, {R.sources.size} sources, \
        {nb} bindings, {nseg} chunk(s) of at most {csize}"
      return
    let nsrc  := R.sources.size
    let nb    := R.bindings.size
    let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
    let base  := f.getId
    -- The SEGMENT LISTS are not emitted here. They exist only to state
    -- `chunk_j e = runBindings seg_j e`, which is a proof artifact, and
    -- quoting a binding list needs `ReifyProof`, which imports this file.
    -- `prove_reified_chunked` emits them.
    --
    -- Both steps are now shared with the SLICED commands below, so the whole
    -- design path and the per-module path emit byte-identical declarations by
    -- construction rather than by two definitions agreeing.
    emitChunkDefs R base csize 0 nseg
    markPhase "reify_chunks_emitted"
    emitChunkedModel R d f csize
    markPhase "reify_model_emitted"
    logInfo m!"reify_design_chunked: {f} emitted, {nsrc} sources, \
      {nb} bindings, {nseg} chunk(s) of at most {csize}"
  | _ => throwUnsupportedSyntax

/-- `reify_chunks_slice <cert> as <name> size <n> from <lo> upto <hi>` — emit
ONLY the chunk functions `<name>.chunk{lo} … <name>.chunk{hi-1}`.

For building the model side as SEVERAL modules, the way the compiler facts
already are. A chunk body depends on nothing but its own slice of the
residual, so a range emits exactly what the whole-design command emits for
that range -- it calls the same `emitChunkDefs`, so this is shared code, not
a second implementation that has to be kept in step.

This emits NO model: `<name>` itself does not exist after it, and
`reify_model_only` builds it once every slice is in scope. -/
syntax (name := reifyChunksSlice) "reify_chunks_slice " ident " as " ident
  " size " num " from " num " upto " num : command

@[command_elab reifyChunksSlice]
def elabReifyChunksSlice : CommandElab := fun stx => do
  match stx with
  | `(command| reify_chunks_slice $d:ident as $f:ident size $sz from $lo upto $hi) => do
    let R ← residualOf "reify_chunks_slice" d
    let csize := max 1 sz.getNat
    let nb    := R.bindings.size
    let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
    let lo' := lo.getNat
    let hi' := hi.getNat
    if hi' > nseg then
      throwError "reify_chunks_slice: upto {hi'} exceeds the {nseg} chunk(s) this \
        design has at size {csize}. A slice past the end would emit nothing and \
        leave a gap no import could fill."
    if lo' > hi' then
      throwError "reify_chunks_slice: from {lo'} is past upto {hi'}."
    emitChunkDefs R f.getId csize lo' hi'
    logInfo m!"reify_chunks_slice: {f} chunks [{lo'}, {hi'}) of {nseg} emitted"
  | _ => throwUnsupportedSyntax

/-- `reify_model_only <cert> as <name> size <n>` — emit ONLY the model `<name>`,
over chunk functions that are already in scope.

The counterpart of `reify_chunks_slice`: the chunks come from imported modules
and this ties them together. It REFUSES if any chunk is missing, because the
model would otherwise be emitted against an unresolved name and fail later
with an error that does not say which slice was not imported. -/
syntax (name := reifyModelOnly) "reify_model_only " ident " as " ident
  " size " num : command

@[command_elab reifyModelOnly]
def elabReifyModelOnly : CommandElab := fun stx => do
  match stx with
  | `(command| reify_model_only $d:ident as $f:ident size $sz) => do
    let R ← residualOf "reify_model_only" d
    let csize := max 1 sz.getNat
    let nb    := R.bindings.size
    let nseg  := if nb == 0 then 1 else (nb + csize - 1) / csize
    let base  := f.getId
    let env ← getEnv
    for j in [0 : nseg] do
      let nm := base ++ Name.mkSimple s!"chunk{j}"
      if !(env.contains nm) then
        throwError "reify_model_only: `{nm}` is not in scope. The model spans \
          {nseg} chunk(s) at size {csize}; import the module holding this one. \
          Emitting the model over a missing chunk is what this refuses."
    emitChunkedModel R d f csize
    logInfo m!"reify_model_only: {f} emitted over {nseg} imported chunk(s)"
  | _ => throwUnsupportedSyntax

/-- `reify_design_shared <designCert> as <name>` — OPT-IN, under development.

NOT CHUNKED, and deliberately not called so. This emits ONE monolithic
let-chain over every binding. Bounded chunk functions -- `SlotEnv → SlotEnv`
over 16-64 pushes each, with a per-chunk theorem against `runBindings` composed
by `runBindings_append` -- are the next increment and are what a scalability
claim would need; a single let-chain can still meet an elaboration cliff on a
design the size of `commit_stage`.

The same emitted meaning as `reify_design_named`, with the DAG's sharing kept at
run time instead of only in the term.

`reify_design_named` gives every binding its own top-level `val{k} e0`, and an
operand is a CALL to one. The term stays linear in node count, which is what it
was for, but a value with `F` consumers is EVALUATED `F` times, recursively, so
one evaluation costs the number of paths rather than the number of nodes.
Measured on `instr_queue_gate` (1,186 bindings): the named model takes 135.86 s
for one sample where the straight-line legacy model takes 18.10 s, both `agree`.

Here each binding is a `let` in ONE function, so it is computed once per sample
however many consumers read it, and the term is still linear in node count --
neither axis carries the reconvergence factor.

Emits only the model. The proof bridge is a separate command; until it exists a
chunked model is RUNTIME ONLY and must not be credited as proved. -/
syntax (name := reifyDesignShared) "reify_design_shared " ident " as " ident : command

@[command_elab reifyDesignShared]
def elabReifyDesignShared : CommandElab := fun stx => do
  match stx with
  | `(command| reify_design_shared $d:ident as $f:ident) => do
    let R ← liftTermElabM do
      let dExpr ← Term.elabTerm d none
      let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
      match compileDesign cert with
      | .error _ => throwError "reify_design_shared: compileDesign refused {d}"
      | .ok R    => pure R
    let nsrc := R.sources.size
    let iId  := mkIdent (Name.mkSimple "i")
    let stId := mkIdent (Name.mkSimple "st")
    let eId  := mkIdent (Name.mkSimple "e")
    let e0   := mkIdent (Name.mkSimple "e0")
    let vId  := fun (k : Nat) => mkIdent (Name.mkSimple s!"v{k}")
    -- A ROOT reads a source from `e0` or a produced slot from its local.
    let rootRef : Bool → Nat → MetaM Term := fun isMem r =>
      if r < nsrc then
        (if isMem then `(Compiler.refMem $e0 $(quote r))
         else `(Compiler.refBV $e0 $(quote r)))
      else pure (vId (r - nsrc))
    let outs : Array Term ← R.outputs.mapM fun o => do
      let v ← liftTermElabM (rootRef false o.slot)
      `(bv_resize $(quote o.width) $v)
    let flops : Array Term ← (Array.ofFn (n := R.flopUpdates.size) (fun j => j.val)).mapM
      fun j => do
        let fu := R.flopUpdates[j]!
        let din ← liftTermElabM (rootRef false fu.din)
        let en ← liftTermElabM (match fu.enable with
          | none   => `(none)
          | some e => do `(some $(← rootRef false e)))
        let rp ← liftTermElabM (match fu.resetPin with
          | none   => `(none)
          | some r => do `(some $(← rootRef false r)))
        let rvq ← liftTermElabM (if fu.resetValue < 0
          then `(-(Int.ofNat $(quote fu.resetValue.natAbs)))
          else `(Int.ofNat $(quote fu.resetValue.toNat)))
        let ral := if fu.resetActiveLow then mkIdent ``true else mkIdent ``false
        -- THE EDGE AND asyncReset ARE EMITTED, not defaulted. Building ReifyGen
        -- only typechecks the GENERATOR; the terms it writes are checked when a
        -- design is reified, and a clockless application has type
        -- `Bool -> Bool -> BV` where `BV` is required.
        let aRl := if fu.asyncReset then mkIdent ``true else mkIdent ``false
        `(Compiler.flopNextV $(quote fu.width) $din $en $rp $rvq $ral
            ($(mkIdent ``Compiler.flopAt) $stId $(quote j))
            (Compiler.fires $eId $(quote fu.clock)) $aRl)
    let mems : Array Term ← R.memoryUpdates.mapIdxM fun k mu => do
      let t ← liftTermElabM (rootRef true mu.nextImg)
      let held ← match mu.asyncImg with
        | some a => liftTermElabM (rootRef true a)
        | none   => `($(mkIdent ``Compiler.memAt) $stId $(quote k))
      if mu.commits.isEmpty then
        liftTermElabM `(if Compiler.fires $eId $(quote mu.clock) then $t else $held)
      else
        liftTermElabM (memPickSyntax eId mu t held (rootRef true))
    -- innermost first, then wrap one `let` per binding, outermost = binding 0
    let mut body ← `({ outputs := #[$outs,*],
                       nextState := { flops := #[$flops,*], mems := #[$mems,*] } })
    for k in [0 : R.bindings.size] do
      let idx := R.bindings.size - 1 - k
      let b := R.bindings[idx]!
      let rhs ← liftTermElabM (NamedModel.valSyntax f.getId nsrc true b.rhs)
      body ← `(let $(vId idx):ident := $rhs
               $body)
    let full ← `(let $e0:ident : Compiler.SlotEnv :=
                   Compiler.sourceEnvArr ($d).sources $iId $stId
                 $body)
    elabCommand (← `(command|
      def $f ($eId : Compiler.ClockEdges) ($iId : Compiler.RuntimeInput)
          ($stId : Compiler.RuntimeState) :
          Compiler.RuntimeResult := $full))
    logInfo m!"reify_design_shared: {f} emitted, {nsrc} sources, \
      {R.bindings.size} bindings"
  | _ => throwUnsupportedSyntax

/-- The straight-line body `reify_design` emits for the residual program `R`: the sources
read from `srcs` (a term for an `Array SourceDesc` equal to `R.sources`), then the binding
chain, then the outputs, flops and memories. Shared by `reify_design` (`srcs` = the
certificate's sources) and `ReifyOpt.reify_design_opt` (the optimized program's). -/
def reifiedModel (R : ResidualProgram) (srcs : Term) : TermElabM Term := do
  let nsrc := R.sources.size
  -- sources first: each is one `sourceValue` read, O(1) and outside the chain
  let mut lets : Array (TSyntax `Lean.Parser.Term.doSeqItem) := #[]
  let mut stmts : Array Term := #[]
  -- build innermost result, then wrap in lets from the inside out
  let outs : Array Term ← R.outputs.mapM fun o =>
    `(bv_resize $(quote o.width) $(slotIdent nsrc o.slot))
  -- A MEMORY HOLDS ON A QUIET DOMAIN (see `denoteResidual`).
  let mems : Array Term ← R.memoryUpdates.mapIdxM fun k m => do
    -- the held image: the async reset's (decision #2), else the stored one
    let held ← match m.asyncImg with
      | some a => pure (slotIdent nsrc a)
      | none   => `($(mkIdent ``Compiler.memAt) st $(quote k))
    if m.commits.isEmpty then
      `(if Compiler.fires e $(quote m.clock) then $(slotIdent nsrc m.nextImg) else $held)
    else
      memPickSyntax (← `(e)) m (slotIdent nsrc m.nextImg) held
        (fun r => pure (slotIdent nsrc r))
  -- THE HAND-ROLLED FLOP UPDATE WAS CLOCKLESS, and could not be repaired
  -- in place: it applied the reset whenever the pin was asserted and
  -- otherwise took `din` or held on the ENABLE alone, with no notion of an
  -- edge. `flopNext`'s rule is three-way -- a quiet domain holds, except
  -- for an ASYNCHRONOUS reset, which does not wait for an edge -- so this
  -- path now emits the same `flopNextV` application as the other three.
  -- One rule in one place, and `flopNext_eq` already bridges it.
  let flops : Array Term ← R.flopUpdates.mapIdxM fun idx fu => do
    let din := slotIdent nsrc fu.din
    let en ← match fu.enable with
      | none   => `(none)
      | some e => `(some $(slotIdent nsrc e))
    let rp ← match fu.resetPin with
      | none   => `(none)
      | some r => `(some $(slotIdent nsrc r))
    let rvq ← quoteInt fu.resetValue
    let ral := if fu.resetActiveLow then mkIdent ``true else mkIdent ``false
    let aRl := if fu.asyncReset then mkIdent ``true else mkIdent ``false
    `(Compiler.flopNextV $(quote fu.width) (bv_resize $(quote fu.width) $din)
        $en $rp $rvq $ral ($(mkIdent ``Compiler.flopAt) st $(quote idx))
        (Compiler.fires e $(quote fu.clock)) $aRl)
  let mut res ← `({ outputs := #[$outs,*],
                    nextState := { flops := #[$flops,*], mems := #[$mems,*] } })
  -- wrap the binding chain, innermost last
  for k in [0 : R.bindings.size] do
    let k' := R.bindings.size - 1 - k
    let b := R.bindings[k']!
    let nm := mkIdent (Name.mkSimple s!"v{k'}")
    let rhs ← rhsSyntax nsrc b.rhs
    res ← `(let $nm := $rhs; $res)
  for j in [0 : nsrc] do
    let j' := nsrc - 1 - j
    let nm := mkIdent (Name.mkSimple s!"s{j'}")
    let acc ← match R.sources[j']! with
      | .memImg _ _ _ | .memConst _ _ _ =>
          `(let $nm := (sourceValue i st $srcs[$(quote j')]!).asMem; $res)
      | _ => `(let $nm := (sourceValue i st $srcs[$(quote j')]!).asBV; $res)
    res := acc
  let _ := lets; let _ := stmts
  pure res

/-- `reify_design <designCert> as <name>` -/
syntax (name := reifyDesign) "reify_design " ident " as " ident : command

@[command_elab reifyDesign]
def elabReifyDesign : CommandElab := fun stx => do
  match stx with
  | `(command| reify_design $d:ident as $f:ident) => do
    let R ← liftTermElabM do
      let dExpr ← Term.elabTerm d none
      let cert ← unsafe evalExpr DesignCert (mkConst ``DesignCert) dExpr
      match compileDesign cert with
      | .error _ => throwError "reify_design: compileDesign refused {d}"
      | .ok R    => pure R
    let nsrc := R.sources.size
    let body ← liftTermElabM (reifiedModel R (← `(($d).sources)))
    elabCommand (← `(command|
      def $f (e : Compiler.ClockEdges) (i : RuntimeInput) (st : RuntimeState) :
          RuntimeResult := $body))
    logInfo m!"reify_design: {f} emitted, {nsrc} sources, {R.bindings.size} bindings"
  | _ => throwUnsupportedSyntax

end Compiler
