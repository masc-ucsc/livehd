/-
Conformance of the engines `EngineSelector` builds (`HDLProof/Run/Engine`).

  (cd formal/lean && LEAN_PATH=$PWD/.olean-dev lean --run ../../pass/lean/tools/tests/engine_check.lean \
     <cycles> <cert.dcert> [<cert.dcert> ...])

`EngineSelector_*_sound` and `EngineSelector_fp_agree` PROVE what these runs check. For each certificate,
every route and knob combination (ir staged and raw; ref; vc optimized or not, each with the
event-driven step on tables and on functions, the scan step and the full step; fp's encoded
engine with and without shared tails, its memory images as trees (`fpmem:tree`, with and without
shared tails) and as chains (`fpmem:chain`) besides `fpmem:auto`'s choice, and its earlier step
`loop:full`) runs `<cycles>` cycles of pseudo-random inputs and clock edges (a fixed
generator, so every engine sees the same ticks; `ticksOf` says how they exercise a design: reset
inputs mostly inactive with pulses, corner values, every clock both firing and quiet) four ways:
- plain: one step per cycle;
- twice: each cycle first steps from the state with other inputs, drops that result, then steps
  from the SAME state with the real inputs (a closed loop's guess and final step without a peek);
- peeked: each cycle peeks with other inputs, peeks with the real inputs (both outputs checked
  against ref's), then steps (a closed loop with a peek; plain for an engine without one);
- reloaded: halfway, the state is replaced by the engine's reload of the restored checkpoint of
  what it stands for (compaction; vc keeps its environment);
- moore: a Moore closed loop's engine (`SelectedEngine.mooreEngine`: the route's own peek, or one
  that evaluates the design's output cone, `Compiler/Moore`'s `coneOutputs`, whatever its size):
  each cycle peeks with other inputs
  and, on a design `isMoore` accepts, checks those outputs against ref's on the real inputs and
  steps from there; on any other design it peeks again with the real inputs (checked), then steps
  (plain for an engine with no peek at all, vc `inc:off`).
Each run's outputs must be `ref`'s, cycle by cycle, and its final checkpoint `ref`'s, byte for
byte (fp's state agrees with `ref`'s below every memory's depth, which is all a checkpoint
reads). Every combination must build on every certificate given (a route that is not built is a
failure, so none drops out silently), and the run count must be combinations x 5 modes x
certificates. `Knobs.parse` must map
the drivers' options as the module header's table says. A control: `ref` with every clock
firing on every cycle must differ from `ref` on at least one certificate, or the ticks do not
exercise the edges and the comparison proves little.

Coverage, per certificate, on `ref`'s run (the comparison proves little on a run that does not
exercise the design): its outputs must take at least `minDistinct` distinct vectors (fewer only
when they have fewer values or the run fewer cycles); when it has flops, some flop bit must
change; when it has flops or memories, the all-clocks control must fire on it alone; and when the
run has at least 16 cycles, every clock must fire on some cycle and be quiet on another. A
certificate that fails any of these FAILS, unless `constantOutputs` lists it (by example name or
file name) with the reason; a listed certificate that passes them all fails too (a stale entry).
Each certificate's line gives the counts: distinct output vectors, flop bits that changed, input
bits that changed.

With `--examples` in place of the certificates, the certificates are the in-Lean examples
lgraph-sim carries (`Compiler.Direct.Examples.registry`, all but the 200,000-node chain), so the
check needs no lhd. There a route may refuse an example only where `exampleRefusals` lists it,
with the start of the refusal's message (none today: every route, fp included, builds all 9);
every other combination must build, and the run count is the combinations built x 5 modes
(today 16 x 5 x 9 = 720). And each of the 14 malformed examples (`Examples.rejectRegistry`)
must be refused by `EngineSelector` on the ir route, with the direct simulator's message: one
that builds is a failure.

The fpmem controls, on every certificate with memories (`fpMemControls`): the encoded engine's
load holds one tree image per memory under `fpmem:tree` and one chain per memory under
`fpmem:chain`, so the tree runs really run on trees; and a word that is not a `BV`, put into the
loaded chains, makes the tree builder (`StateM.toTrees?`, the whole-table check where a tree is
built) refuse the state, while the loaded chains themselves are accepted.

Prints `PASS engine: <n> runs` or one `FAIL` line per run or option list that went wrong.
-/
import HDLProof.Run.Engine
import HDLProof.Run.Stim
import LeanSemanticPrimitives.Compiler.CertIOCodec
import LeanSemanticPrimitives.Compiler.Ckpt
import LeanSemanticPrimitives.Compiler.DirectExamples

open Compiler HDLProof HDLProof.Run

/-- A 64-bit mixer (splitmix64's finalizer): every bit of the result depends on every bit of `x`,
so draws for neighbouring cycles and inputs are unrelated. (The linear congruential generator
used before drew a 1-bit input from one low bit of the state, which nearly alternated from cycle
to cycle: an active-low reset was asserted every other cycle, and a counter behind it never
showed anything but 0.) -/
def mix (x : UInt64) : UInt64 :=
  let x := (x ^^^ (x >>> 30)) * 0xBF58476D1CE4E5B9
  let x := (x ^^^ (x >>> 27)) * 0x94D049BB133111EB
  x ^^^ (x >>> 31)

/-- Draw `t` for cycle `k`, stream `j` (an input ordinal, or `clockStream + c` for clock `c`). -/
def rnd (seed : UInt64) (k j : Nat) (t : Nat := 0) : UInt64 :=
  mix (mix (mix (seed + UInt64.ofNat k) + UInt64.ofNat j) + UInt64.ofNat t)

def clockStream : Nat := 1 <<< 32

/-- A random value of `w` bits for cycle `k`, input `j`: as many 64-bit draws as `w` needs. -/
def wide (seed : UInt64) (k j w : Nat) : Nat := Id.run do
  let mut v := 0
  for t in [0:(w + 63) / 64] do
    v := v * 2 ^ 64 + (rnd seed k j (t + 1)).toNat
  return v % 2 ^ w

/-- The inputs that drive a reset, each with its polarity (`true`: active low): the reset input of
an asynchronous flop (`flopQAsync`), and a flop's reset pin when it is an input or an `Op_Not` of
one. The first reading of an input counts. -/
def resetInputs (D : DesignCert) : Std.HashMap Nat Bool := Id.run do
  let inputOf (s : Nat) : Option Nat := match D.sources[s]? with
    | some (.input j _) => some j
    | _ => none
  let mut m : Std.HashMap Nat Bool := {}
  for s in D.sources do
    if let .flopQAsync _ _ ri _ al := s then
      unless m.contains ri do m := m.insert ri al
  for f in D.flops do
    if let some p := f.resetPin then
      let r : Option (Nat × Bool) := match inputOf p, D.nodeAt? p with
        | some j, _ => some (j, f.resetActiveLow)
        | none, some { op := .Op_Not, deps := ds, .. } => (ds[0]?.bind inputOf).map (·, !f.resetActiveLow)
        | _, _ => none
      if let some (j, al) := r then
        unless m.contains j do m := m.insert j al
  return m

/-- The ticks of an `n`-cycle run from seed `seed`, made to exercise the design:
- a reset input (`resetInputs`) is inactive except on pulses (one cycle in 16, at random, and the
  middle cycle of the run): a reset asserted on half the cycles holds a counter at its reset
  value, and the comparison then sees one output vector;
- every other input takes a random value of its width, except on one cycle in 16 each: 0 and all
  ones (the corners a comparison or a carry turns on);
- clock `c` fires by blocks of 4 cycles, the block's kind turning with the block and the clock:
  every cycle, three in four (at random), every other cycle, one in four (at random). Within 16
  cycles every clock fires and is quiet, together with the others and apart from them. -/
def ticksOf (D : DesignCert) (seed : UInt64) (n : Nat) : Array (ClockEdges × RuntimeInput) := Id.run do
  let rst := resetInputs D
  let mut out : Array (ClockEdges × RuntimeInput) := #[]
  for k in [0:n] do
    let mut ins : RuntimeInput := #[]
    for j in [0:maxInput D] do
      let w := inputWidth D j
      let r := rnd seed k j
      let v : Nat := match rst[j]? with
        | some activeLow =>
          let on := r % 16 == 0 || k == n / 2
          if activeLow then (if on then 0 else 2 ^ w - 1) else (if on then 1 else 0)
        | none =>
          match (r >>> 60).toNat with
          | 0 => 0
          | 1 => 2 ^ w - 1
          | _ => wide seed k j w
      ins := ins.push (mk_bv w (Int.ofNat v))
    let mut es : ClockEdges := #[]
    for c in [0:D.clocks.size] do
      let r := rnd seed k (clockStream + c)
      es := es.push (match (k / 4 + c) % 4 with
        | 0 => true
        | 1 => r % 4 != 0
        | 2 => (k + c) % 2 == 0
        | _ => r % 4 == 0)
    out := out.push (es, ins)
  return out

/-- The set bits of `x`. -/
def popcount (x : Nat) : Nat := Id.run do
  let mut x := x
  let mut c := 0
  while x > 0 do
    c := c + x % 2
    x := x / 2
  return c

/-- A run's outputs (one line per cycle) and its final checkpoint. -/
structure Res where
  outs : Array String
  ckpt : ByteArray
  /-- per flop, the bits that changed on some cycle (a run with `track`) -/
  toggled : Array Nat := #[]

inductive Mode where
  | plain | twice | peeked | reloaded | moore
deriving BEq, Repr

def Mode.name : Mode → String
  | .plain => "plain" | .twice => "twice" | .peeked => "peeked" | .reloaded => "reloaded"
  | .moore => "moore"

def outLine (o : Array BV) : String := " ".intercalate (o.toList.map fun b => toString (bv_uint b))

/-- Run engine `E` from `s0` for `n` cycles of `ticks` in mode `m`; `refOuts` (ref's lines, when
given) checks the peeks; `track` records which flop bits change; `moore`: the design passes
`Moore.isMoore` (mode `moore`). -/
def runE {σ : Type} (D : DesignCert) (E : Engine σ) (s0 : RuntimeState) (n : Nat)
    (ticks : Array (ClockEdges × RuntimeInput)) (m : Mode) (refOuts : Array String := #[])
    (track : Bool := false) (moore : Bool := false) : Except String Res := do
  let mut q := E.load s0
  let mut outs : Array String := #[]
  let flopsOf (q : σ) : Array Nat := if track then (E.view q).flops.map fun b => (bv_uint b).toNat else #[]
  let mut prevF := flopsOf q
  let mut toggled : Array Nat := prevF.map fun _ => 0
  for k in [0:n] do
    if m == .reloaded && k == n / 2 then
      q := E.reload q (Ckpt.restore (Ckpt.save D 0 k #[] (E.view q)))
    let (e, i) := ticks[k]!
    -- the guess: every input inverted
    let g := i.map fun b => mk_bv b.width (Int.ofNat (2 ^ b.width - 1) - bv_uint b)
    if m == .twice then
      -- its result is dropped
      match E.step e g q with
      | .error (err, _) => throw s!"cycle {k} (guess): {err}"
      | .ok _ => pure ()
    if m == .peeked then
      if let some pk := E.peek? then
        match pk e g q with
        | .error (err, _) => throw s!"cycle {k} (peek): {err}"
        | .ok (_, q1) =>
          match pk e i q1 with
          | .error (err, _) => throw s!"cycle {k} (peek): {err}"
          | .ok (o, q2) =>
            if let some r := refOuts[k]? then
              if outLine o != r then throw s!"cycle {k}: peek {outLine o} vs ref {r}"
            q := q2
    if m == .moore then
      if let some pk := E.peek? then
        match pk e g q with
        | .error (err, _) => throw s!"cycle {k} (peek): {err}"
        | .ok (og, q1) =>
          if moore then
            -- one peek, with other inputs: a Moore design's outputs are the real inputs' too
            if let some r := refOuts[k]? then
              if outLine og != r then throw s!"cycle {k}: Moore peek {outLine og} vs ref {r}"
            q := q1
          else
            match pk e i q1 with
            | .error (err, _) => throw s!"cycle {k} (peek): {err}"
            | .ok (o, q2) =>
              if let some r := refOuts[k]? then
                if outLine o != r then throw s!"cycle {k}: peek {outLine o} vs ref {r}"
              q := q2
    match E.step e i q with
    | .error (err, _) => throw s!"cycle {k}: {err}"
    | .ok (o, q') =>
      outs := outs.push (outLine o)
      q := q'
      if track then
        let f := flopsOf q
        toggled := (toggled.zip (prevF.zip f)).map fun (t, a, b) => t ||| (a ^^^ b)
        prevF := f
  return { outs, ckpt := Ckpt.render (Ckpt.save D 0 n #[] (E.view q)), toggled }

/-- The combinations every certificate runs. -/
def combos : List (String × Knobs) :=
  [("ir", { route := .ir }), ("ir raw", { route := .ir, irStaged := false })] ++
  ([true, false].flatMap fun opt =>
    let o := if opt then "" else " opt:off"
    [(s!"vc{o}", { route := .vc, vcOpt := opt }),
     (s!"vc{o} mem:fun", { route := .vc, vcOpt := opt, vcMem := .func }),
     (s!"vc{o} inc:scan", { route := .vc, vcOpt := opt, vcInc := .scan }),
     (s!"vc{o} inc:off", { route := .vc, vcOpt := opt, vcInc := .off })]) ++
  [("fp", { route := .fp }), ("fp share:off", { route := .fp, fpShare := false }),
   ("fp loop:full", { route := .fp, fpLoopFull := true }),
   -- the memory images as trees and as chains, whatever `fpmem:auto` picks for the design
   ("fp fpmem:tree", { route := .fp, fpMem := .tree }),
   ("fp fpmem:tree share:off", { route := .fp, fpMem := .tree, fpShare := false }),
   ("fp fpmem:chain", { route := .fp, fpMem := .chain })]

def knobKey (k : Knobs) : String :=
  s!"{k.route.name} opt={k.vcOpt} inc={repr k.vcInc} mem={repr k.vcMem} staged={k.irStaged} \
    share={k.fpShare} compact={k.compact} fpmem={repr k.fpMem}"

/-- `Knobs.parse` on the drivers' options: the expected knobs (from the defaults) and leftovers,
or an error. -/
def parseCases : List (List String × Option (Knobs × List String)) :=
  [([], some ({}, [])),
   (["route:ir", "opt:off"], some ({ route := .ir, vcOpt := false, fpShare := false }, [])),
   (["route:tv"], some ({ route := .vc }, [])),
   (["route:fp", "share:off"], some ({ route := .fp, fpShare := false }, [])),
   (["inc:scan"], some ({ vcInc := .scan }, [])),
   (["inc:off", "inc:scan"], some ({ vcInc := .off }, [])),
   (["inc:scan", "inc:off"], some ({ vcInc := .off }, [])),
   (["max:5", "mem:fun", "trace:d", "ir:raw"], some ({ vcMem := .func, irStaged := false }, ["max:5", "trace:d"])),
   (["compact:0"], some ({ compact := some 0 }, [])),
   (["compact:7", "compact:256"], some ({ compact := some 256 }, [])),
   (["compact:x"], none),
   (["route:zz"], none),
   (["route:fp", "fpmem:tree"], some ({ route := .fp, fpMem := .tree }, [])),
   (["fpmem:tree", "fpmem:chain"], some ({ fpMem := .chain }, [])),
   (["fpmem:chain", "fpmem:auto", "max:3"], some ({ fpMem := .auto }, ["max:3"])),
   (["fpmem:trees"], none)]

/-- `--examples`: the routes that may refuse an example, as (example, combination, the start of
the message `EngineSelector` gives); every other combination must build. None today. -/
def exampleRefusals : List (String × String × String) := []

/-- The distinct output vectors a certificate's run must show (fewer only when its outputs have
fewer values, or the run fewer cycles). -/
def minDistinct : Nat := 4

/-- Certificates the coverage check may not fail, each with the reason (outputs that stay constant
on any inputs, say): by example name, or by file name. None today. -/
def constantOutputs : List (String × String) := []

/-- What `ref`'s run of a certificate leaves unexercised (empty: nothing), and its counts: `n`
cycles of `ticks`, `ref`'s result (with `track`), whether firing every clock changed it. -/
def coverage (D : DesignCert) (n : Nat) (ticks : Array (ClockEdges × RuntimeInput)) (ref : Res)
    (ctrl : Bool) : List String × String := Id.run do
  let distinct := (ref.outs.foldl (fun (acc : Std.HashSet String) o => acc.insert o) {}).size
  let outBits := D.outputs.foldl (fun a o => a + o.width) 0
  let need := min minDistinct (min n (2 ^ outBits))
  let flopBits := D.flops.foldl (fun a f => a + f.width) 0
  let flopTog := ref.toggled.foldl (fun a t => a + popcount t) 0
  -- the input bits that change between two cycles of the ticks
  let mut inTog : Array Nat := #[]
  for k in [1:n] do
    let a := ticks[k - 1]!.2
    let b := ticks[k]!.2
    inTog := (List.range b.size).toArray.map fun j =>
      inTog.getD j 0 ||| ((bv_uint (a.getD j default)).toNat ^^^ (bv_uint b[j]!).toNat)
  let inBits := (List.range (maxInput D)).foldl (fun a j => a + inputWidth D j) 0
  let mut bad : List String := []
  if distinct < need then
    bad := bad ++ [s!"{distinct} distinct output vectors, fewer than {need}"]
  if flopBits > 0 && flopTog == 0 then
    bad := bad ++ [s!"no bit of the {D.flops.size} flops changes"]
  if D.flops.size + D.memories.size > 0 && !ctrl then
    bad := bad ++ ["firing every clock on every cycle changes nothing (the all-clocks control)"]
  if n ≥ 16 then
    for c in [0:D.clocks.size] do
      unless ticks.any (fun t => t.1.getD c false) && ticks.any (fun t => !t.1.getD c false) do
        bad := bad ++ [s!"clock {c} does not both fire and stay quiet"]
  return (bad, s!"{n} cycles, {distinct} distinct output vectors, {flopTog} of {flopBits} flop bits \
    and {inTog.foldl (fun a t => a + popcount t) 0} of {inBits} input bits changed")

/-- The tree images (`memTreeTag`) and chain images (`memImgTag`) in an encoded state's memory
list. -/
def imgKinds (sv : Projection.Val) : Nat × Nat :=
  match sv with
  | .ctor _ [_, ms] =>
    let rec go : Projection.Val → Nat × Nat → Nat × Nat
      | .cons (.ctor t _) rest, (a, b) =>
        go rest (if t = Projection.memTreeTag then (a + 1, b) else if t = Projection.memImgTag then (a, b + 1) else (a, b))
      | .cons _ rest, acc => go rest acc
      | _, acc => acc
    go ms (0, 0)
  | _ => (0, 0)

/-- The `fpmem` controls on design `D` (with memories): `fpEncEngine`'s load under trees holds
one tree image per memory and no chain, under chains the reverse (so the tree runs above run on
trees); a word that is not a `BV`, put into the loaded state's first image, is refused by the
whole-table check where the tree is built (`toTrees?`) and, under chains, by the primitives'
gate (the step fails); in a tree, a read of that word refuses. -/
def fpMemControls (cert : String) (D : DesignCert) (s0 : RuntimeState) : List String := Id.run do
  if D.memories.size == 0 then return []
  match fpResidual D with
  | .error e => return [s!"{cert}: fpmem control: no residual: {e}"]
  | .ok R =>
    match Projection.HwMem.mkMemSimOfW D R with
    | none => return [s!"{cert}: fpmem control: the residual is not admitted"]
    | some sim =>
      let mut bad : List String := []
      let qt := (fpEncEngine D sim none true).load s0
      let qc := (fpEncEngine D sim none false).load s0
      if imgKinds qt.sv != (D.memories.size, 0) then
        bad := bad ++ [s!"{cert}: fpmem:tree loads {imgKinds qt.sv} (trees, chains), not {D.memories.size} trees"]
      if imgKinds qc.sv != (0, D.memories.size) then
        bad := bad ++ [s!"{cert}: fpmem:chain loads {imgKinds qc.sv} (trees, chains), not {D.memories.size} chains"]
      -- a bad word in the chain state: the tree builder refuses the state
      match qc.sv with
      | .ctor t [fs, .cons (.ctor ti [.cons _ ws, dv]) rest] =>
        let badChain := Projection.Val.ctor t [fs, .cons (.ctor ti [.cons (.int 5) ws, dv]) rest]
        if (Projection.StateM.toTrees? badChain).isSome then
          bad := bad ++ [s!"{cert}: toTrees? built trees from a chain with a word that is not a BV"]
        if (Projection.StateM.toTrees? qc.sv).isNone then
          bad := bad ++ [s!"{cert}: toTrees? refused the loaded chains"]
      | _ => bad := bad ++ [s!"{cert}: the chain state has an unexpected shape"]
      return bad

/-- The certificates of a run: the files given, or the in-Lean examples (`--examples`). -/
def certsOf (args : List String) : IO (Except String (List (String × DesignCert))) := do
  if args == ["--examples"] then
    return .ok (Compiler.Direct.Examples.registry.filter (·.1 != "chain-200k"))
  let mut out := []
  for cert in args do
    match CertIO.readCertChecked (← IO.FS.readBinFile cert) with
    | .ok D => out := out ++ [(cert, D)]
    | .error e => return .error s!"{cert}: {e}"
  return .ok out

def main (args : List String) : IO UInt32 := do
  let mut fails := 0
  let mut runs := 0
  let mut wantRuns := 0
  let mut controlHit := false
  for (opts, want) in parseCases do
    let got := (Knobs.parse {} opts).toOption.map fun (k, r) => (knobKey k, r)
    let want' := want.map fun (k, r) => (knobKey k, r)
    unless got == want' do
      IO.println s!"FAIL parse {opts}: got {got}, want {want'}"
      fails := fails + 1
  match args with
  | cyc :: certArgs@(_ :: _) =>
    let some n := cyc.toNat? | IO.eprintln s!"cycles {repr cyc} is not a number"; return 2
    let examples := certArgs == ["--examples"]
    let certs ← match ← certsOf certArgs with
      | .ok cs => pure cs
      | .error e => do IO.println s!"FAIL {e}"; return 1
    for (cert, D) in certs do
      let ticks := ticksOf D 12345 n
      let s0 := Direct.resetState D
      let moore := Moore.isMoore D
      let ref ← match EngineSelector D { route := .ref } with
        | .error e => do IO.println s!"FAIL {cert}: ref: {e.message}"; return 1
        | .ok b => match runE D b.engine s0 n ticks .plain (track := true) with
          | .ok r => pure r
          | .error e => do IO.println s!"FAIL {cert}: ref: {e}"; return 1
      for (name, k) in combos do
        let allowed := if examples then
            exampleRefusals.find? fun (c, r, _) => c == cert && r == name
          else none
        match EngineSelector D k with
        | .error e =>
          -- every route and knob combination must build on these certificates: a route that is
          -- not built would otherwise drop out of the run count and the run still pass
          match allowed with
          | some (_, _, msg) =>
            unless e.message.startsWith msg do
              IO.println s!"FAIL {cert}: {name}: refused for another reason: {e.message}"; fails := fails + 1
          | none => IO.println s!"FAIL {cert}: {name}: not built: {e.message}"; fails := fails + 1
        | .ok b =>
          if allowed.isSome then
            IO.println s!"FAIL {cert}: {name}: built, but the list says the route refuses it"; fails := fails + 1
          wantRuns := wantRuns + 5
          for m in [Mode.plain, .twice, .peeked, .reloaded, .moore] do
            runs := runs + 1
            let E := if m == .moore then b.mooreEngine (Moore.conePlan D) else b.engine
            match runE D E s0 n ticks m ref.outs (moore := moore) with
            | .error e =>
              IO.println s!"FAIL {cert}: {name} {m.name}: {e}"; fails := fails + 1
            | .ok r =>
              match (List.range n).find? fun c => r.outs[c]! != ref.outs[c]! with
              | some c =>
                IO.println s!"FAIL {cert}: {name} {m.name}: cycle {c}: {r.outs[c]!} vs ref {ref.outs[c]!}"
                fails := fails + 1
              | none =>
                unless r.ckpt.data == ref.ckpt.data do
                  IO.println s!"FAIL {cert}: {name} {m.name}: final checkpoint differs from ref's"
                  fails := fails + 1
      -- the fpmem controls: trees and chains are what the knob says, a bad word is refused
      for f in fpMemControls cert D s0 do
        IO.println s!"FAIL {f}"; fails := fails + 1
      -- the control: every clock fires
      let allE : Engine RuntimeState :=
        Engine.ofStep "all-clocks" fun e i s => .ok (interpretDesign D (e.map fun _ => true) i s)
      let ctrl := match runE D allE s0 n ticks .plain with
        | .ok r => r.outs != ref.outs || r.ckpt.data != ref.ckpt.data
        | .error _ => true
      if ctrl then controlHit := true
      -- coverage: the run exercises this certificate, or the list says why it cannot
      let (bad, counts) := coverage D n ticks ref ctrl
      let key := if examples then cert else ((System.FilePath.mk cert).fileName.getD cert)
      match bad, constantOutputs.find? (·.1 == key) with
      | [], none => IO.println s!"ok {cert}: {counts}{if moore then "; Moore" else ""}"
      | _, some (_, why) =>
        if bad.isEmpty then
          IO.println s!"FAIL {cert}: listed as constant-output ({why}), but its run is covered: {counts}"
          fails := fails + 1
        else IO.println s!"ok {cert}: listed as constant-output ({why}): {counts}"
      | _, none =>
        IO.println s!"FAIL {cert}: coverage: {"; ".intercalate bad} ({counts})"
        fails := fails + 1
    -- the malformed examples: the ir route refuses each, with the direct simulator's message
    if examples then
      for (name, D) in Compiler.Direct.Examples.rejectRegistry do
        match EngineSelector D { route := .ir } with
        | .ok _ => IO.println s!"FAIL {name}: the ir route built a malformed certificate"; fails := fails + 1
        | .error e =>
          unless e.message.startsWith "ir: the direct simulator refuses the certificate:" do
            IO.println s!"FAIL {name}: refused with another message: {e.message}"; fails := fails + 1
      IO.println s!"ok: the ir route refuses all {Compiler.Direct.Examples.rejectRegistry.length} malformed examples"
    -- every combination, in every mode, on every certificate (less the listed refusals)
    if !examples then wantRuns := combos.length * 5 * certs.length
  | _ =>
    IO.eprintln "usage: engine_check <cycles> (<cert.dcert> [<cert.dcert> ...] | --examples)"
    return 2
  unless controlHit do
    IO.println "FAIL control: firing every clock changed nothing on any certificate"
    fails := fails + 1
  unless runs == wantRuns do
    IO.println s!"FAIL engine: {runs} runs, expected {wantRuns} ({combos.length} combinations x 5 modes per certificate, less the listed refusals)"
    fails := fails + 1
  if fails == 0 then
    IO.println s!"PASS engine: {runs} runs"
    return 0
  return 1
