/-
The worked example of `pass/lean/tools/formats/engine.md` (section 7): a program that embeds an
engine. It loads a certificate, picks knobs, builds the engine, runs cycles with a stimulus,
prints the outputs, saves a checkpoint, and continues two cycles from that checkpoint.

  (cd formal/lean && LEAN_PATH=$PWD/.olean-dev lean --run ../../pass/lean/tools/tests/engine_example.lean \
     ../../pass/lean/tools/tests/fixtures/cert_admit_selftest/ram12.dcert 8 <out.ckpt> [route:ir|vc|ref|fp] [knob options])

The stimulus is written for `fixtures/cert_admit_selftest/ram12.dcert` (a 12-word RAM with a combinational read):
four writes, then reads of the words written. `run_tier.sh quick` runs it on every route and
checks the trace, the checkpoint, and that the listing in `engine.md` is this file.
-/
-- engine.md listing: begin
import HDLProof.Run.Engine
import HDLProof.Run.Kit
import HDLProof.Run.Stim
import HDLProof.Run.IoMeta
import LeanSemanticPrimitives.Projection.CertLoadAny

open Compiler HDLProof.Run

/-- The stimulus (`stim v1`): input ordinals from `ram12_io.json`: 1 rp, 2 rw (the read address
`{rp, rw}`), 3 wd, 4 we, 5 wp, 6 ww (the write address `{wp, ww}`). An input a cycle does not
name is 0. -/
def stimText : String := "stim v1
at 0 in 4 1 1
at 0 in 6 2 1
at 0 in 3 8 17
at 0 in 2 2 1
at 1 in 4 1 1
at 1 in 6 2 2
at 1 in 3 8 34
at 1 in 2 2 1
at 2 in 4 1 1
at 2 in 5 2 2
at 2 in 6 2 3
at 2 in 3 8 255
at 2 in 2 2 2
at 3 in 1 2 2
at 3 in 2 2 3
at 4 in 4 1 1
at 4 in 3 8 255
at 6 in 4 1 1
at 6 in 6 2 3
at 6 in 3 8 90
at 6 in 2 2 3
at 7 in 2 2 3
at 8 in 2 2 1
at 9 in 1 2 2
at 9 in 2 2 3
"

/-- Cycles `k .. stop - 1` from engine state `q`. The state goes to the next cycle as this
function's argument, so each step holds the only reference to it (engine.md, section 1). -/
partial def runSteps {σ : Type} (E : Engine σ) (edges : EdgeTab) (tab : StimTab)
    (k stop : Nat) (q : σ) : IO (Except String σ) := do
  if k ≥ stop then return .ok q
  match E.step (edges.at k) (tab.inputAt k) q with
  | .error (why, _) => return .error s!"cycle {k}: refused: {why}"
  | .ok (outs, q') =>
    IO.println s!"STEP {k} {" ".intercalate (outs.toList.map fun o => toString (bv_uint o))}"
    runSteps E edges tab (k + 1) stop q'

def main (args : List String) : IO UInt32 := do
  let cert :: cyc :: out :: opts := args
    | IO.eprintln "usage: engine_example <cert> <cycles> <out.ckpt> [knob options]"; return 2
  let some n := cyc.toNat? | IO.eprintln s!"cycles {repr cyc} is not a number"; return 2
  -- the certificate (DCERT4), admitted as every driver admits it; port names from its _io.json
  let D ← Projection.CertLoadAny.admitFile cert
  let io ← IoMeta.load cert
  -- the knobs: the defaults (vc, optimized, event-driven, memories as tables), then the options
  let (knobs, rest) ← match Knobs.parse {} opts with
    | .ok r => pure r
    | .error e => do IO.eprintln e; return 2
  unless rest.isEmpty do
    IO.eprintln s!"not a knob: {rest}"
    return 2
  -- the stimulus and the edge schedule, as tables built once
  let st ← match parseStim stimText with
    | .ok st => pure st
    | .error e => do IO.eprintln s!"stimulus: {e}"; return 2
  let tab := StimTab.of D st
  let edges := EdgeTab.of D .all (n + 2)
  let hash := designHashLazy D
  -- the engine, in continuation style: its state type `σ` is the route's own
  let r ← withSelectedEngine D knobs fun σ (E : Engine σ) notes => do
    IO.eprintln s!"engine {E.name}"
    for note in notes do IO.eprintln note
    IO.println s!"OUTPUTS {" ".intercalate ((List.range D.outputs.size).map io.outputName)}"
    match ← runSteps E edges tab 0 n (E.load (startState D false)) with
    | .error e => IO.eprintln e; return 1
    | .ok q =>
      -- the checkpoint of the state after `n` cycles, read back and validated
      writeCkpt D hash out n #[] (E.view q)
      match ← readCkpt D hash out with
      | .error r => IO.eprintln r.msg; return 1
      | .ok c =>
        IO.println s!"CKPT cycle {c.cycle}"
        -- two more cycles from the checkpoint, in a new engine state
        match ← runSteps E edges tab c.cycle (c.cycle + 2) (E.load (Ckpt.restore c)) with
        | .error e => IO.eprintln e; return 1
        | .ok _ => return 0
  match r with
  | .ok rc => return rc
  | .error e => IO.eprintln e.message; return 1
-- engine.md listing: end
