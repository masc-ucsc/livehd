/-
`sym_abstract` -- the abstraction driver's trusted checks on a design's decomposition.

    sym_abstract manifest <file.manifest> [emit:<file.lean>] [ns:<Namespace>]

`manifest` reads a manifest file (`formats/abstraction.md`): the components (each a certificate,
whose `_io.json` sidecar gives the port table), their valid/ready channels over named ports, the
wires between channels, the channels open to the environment and the ports the environment drives.
It resolves every port name against the sidecars, builds an `Abstraction.Manifest`, and runs the
checker `Manifest.check` (`HDLProof/Abstraction/Manifest.lean`).

Results: `MANIFEST OK` (exit 0), `MANIFEST REFUSED: <n> fault(s)` with one line per fault, each
naming the component, the channel and the port (exit 1), or a syntax error in the file (exit 2).

`emit:<file.lean>` (with `MANIFEST OK`) writes a Lean file that defines the manifest as a literal
and proves `wf : M.WF` by `Manifest.check_sound M (by decide)`: the kernel evaluates the checker on
the literal. The file's `#print axioms wf` lists the standard axioms only.
-/
import HDLProof.Abstraction.Manifest
import Lean.Data.Json

open HDLProof.Abstraction

namespace SymAbstract

def say (s : String) : IO Unit := do
  IO.println s
  (← IO.getStdout).flush

/-- The ports of a certificate's sidecar: inputs, then outputs, in ordinal order. -/
def sidecarPorts (cert : System.FilePath) : IO (Except String (List PortD)) := do
  let dir := cert.parent.getD "."
  let stem := cert.fileStem.getD ""
  let io := dir / s!"{stem}_io.json"
  unless ← io.pathExists do return .error s!"no sidecar {io}"
  match Lean.Json.parse (← IO.FS.readFile io) with
  | .error e => return .error s!"{io}: {e}"
  | .ok j =>
    let read (kind : String) (d : Dir) : Except String (List PortD) := do
      let arr ← (j.getObjValD kind).getArr?
      let mut out : Array (Nat × PortD) := #[]
      for o in arr do
        let n ← (o.getObjValD "name").getStr?
        let k ← (o.getObjValD "ordinal").getNat?
        let w ← (o.getObjValD "width").getNat?
        out := out.push (k, { name := n, dir := d, width := w })
      return (out.qsort (fun a b => a.1 < b.1)).toList.map (·.2)
    match read "inputs" .inp, read "outputs" .out with
    | .ok i, .ok o => return .ok (i ++ o)
    | .error e, _ => return .error s!"{io}: inputs: {e}"
    | _, .error e => return .error s!"{io}: outputs: {e}"

/-- A component as read: its name, port table and the channel lines naming its ports. -/
structure CompR where
  name  : String
  cert  : String
  ports : List PortD
  chans : Array ChanD := #[]
  /-- names that did not resolve, by the out-of-range index they were given -/
  unknown : Array (Nat × String) := #[]
deriving Inhabited

/-- A port name's index, or a fresh index past the table for a name that does not resolve. -/
def resolve (c : CompR) (nm : String) : CompR × Nat :=
  match c.ports.findIdx? (·.name == nm) with
  | some i => (c, i)
  | none =>
    match c.unknown.find? (·.2 == nm) with
    | some (i, _) => (c, i)
    | none =>
      let i := c.ports.length + c.unknown.size
      ({ c with unknown := c.unknown.push (i, nm) }, i)

def portName (c : CompR) (i : Nat) : String :=
  match c.ports[i]? with
  | some p => p.name
  | none => match c.unknown.find? (·.1 == i) with
    | some (_, n) => n
    | none => s!"#{i}"

def words (l : String) : List String :=
  ((l.splitOn "#").headD "").splitOn " " |>.filter (· ≠ "") |>.map (·.trimAscii.toString)
    |>.filter (· ≠ "")

def optOf (ws : List String) (k : String) : Option String :=
  ws.findSome? (fun t => (t.dropPrefix? (k ++ ":")).map (·.toString))

/-- Read a manifest file (paths relative to the file). -/
def readManifest (path : System.FilePath) : IO (Except String (String × Array CompR × List (String × String) ×
    List String × List (String × String))) := do
  let base := path.parent.getD "."
  let mut name := (path.fileStem.getD "manifest")
  let mut comps : Array CompR := #[]
  let mut wires : List (String × String) := []
  let mut opens : List String := []
  let mut envs : List (String × String) := []
  let mut ln := 0
  for raw in (← IO.FS.readFile path).splitOn "\n" do
    ln := ln + 1
    match words raw with
    | [] => pure ()
    | ["manifest", n] => name := n
    | ["comp", n, cert] =>
      let cp := base / cert
      match ← sidecarPorts cp with
      | .error e => return .error s!"line {ln}: {e}"
      | .ok ps => comps := comps.push { name := n, cert := cp.toString, ports := ps }
    | "chan" :: cn :: ch :: d :: rest =>
      let some ci := comps.findIdx? (·.name == cn) | return .error s!"line {ln}: no component {cn}"
      let dir ← match d with
        | "in" => pure Dir.inp
        | "out" => pure Dir.out
        | _ => return .error s!"line {ln}: direction is in or out, got {d}"
      let some v := optOf rest "valid" | return .error s!"line {ln}: chan needs valid:[!]<port>"
      let some r := optOf rest "ready" | return .error s!"line {ln}: chan needs ready:[!]<port>"
      let (vneg, v) := if v.startsWith "!" then (true, (v.drop 1).toString) else (false, v)
      let (neg, r) := if r.startsWith "!" then (true, (r.drop 1).toString) else (false, r)
      let fs := ((optOf rest "fields").getD "").splitOn "," |>.filter (· ≠ "")
      let mut c := comps[ci]!
      let (c1, vi) := resolve c v
      let (c2, ri) := resolve c1 r
      c := c2
      let mut fields : List (String × Nat) := []
      for f in fs do
        match f.splitOn "=" with
        | [fn, pn] =>
          let (c3, pi) := resolve c pn
          c := c3
          fields := fields ++ [(fn, pi)]
        | _ => return .error s!"line {ln}: a field is <name>=<port>, got {f}"
      c := { c with chans := c.chans.push { name := ch, dir, valid := vi, ready := ri, validNeg := vneg, readyNeg := neg, fields } }
      comps := comps.set! ci c
    | ["wire", s, ">", d] => wires := wires ++ [(s, d)]
    | ["open", s] => opens := opens ++ [s]
    | ["env", cn, ps] => envs := envs ++ ((ps.splitOn ",").filter (· ≠ "")).map (cn, ·)
    | w => return .error s!"line {ln}: cannot read {w}"
  return .ok (name, comps, wires, opens, envs)

def chanRef (comps : Array CompR) (s : String) : Except String ChanRef := do
  match s.splitOn "." with
  | [cn, ch] =>
    let some ci := comps.findIdx? (·.name == cn) | throw s!"no component {cn}"
    let some ki := comps[ci]!.chans.findIdx? (·.name == ch) | throw s!"no channel {cn}.{ch}"
    return (ci, ki)
  | _ => throw s!"a channel is <comp>.<chan>, got {s}"

/-- A fault with port indices rendered by name (an index past the table is the unknown name). -/
def renderFault (comps : Array CompR) (f : Fault) : String :=
  match f with
  | .missingPort c ch r i =>
    match comps.find? (·.name == c) with
    | some cr => s!"missing port: {c}.{ch} {r} names {portName cr i}, which {c}'s sidecar ({cr.cert}) does not have"
    | none => f.render
  | _ => f.render

def manifestMain (file : String) (rest : List String) : IO UInt32 := do
  match ← readManifest file with
  | .error e => IO.eprintln s!"{file}: {e}"; return 2
  | .ok (name, comps, wires, opens, envs) =>
    let mut ws : List Wire := []
    for (s, d) in wires do
      match chanRef comps s, chanRef comps d with
      | .ok a, .ok b => ws := ws ++ [{ src := a, dst := b }]
      | .error e, _ => IO.eprintln s!"{file}: wire {s} > {d}: {e}"; return 2
      | _, .error e => IO.eprintln s!"{file}: wire {s} > {d}: {e}"; return 2
    let mut os : List ChanRef := []
    for s in opens do
      match chanRef comps s with
      | .ok a => os := os ++ [a]
      | .error e => IO.eprintln s!"{file}: open {s}: {e}"; return 2
    let mut es : List (Nat × Nat) := []
    let mut comps := comps
    for (cn, pn) in envs do
      let some ci := comps.findIdx? (·.name == cn) | IO.eprintln s!"{file}: env: no component {cn}"; return 2
      let (c, pi) := resolve comps[ci]! pn
      comps := comps.set! ci c
      es := es ++ [(ci, pi)]
    let M : Manifest := { name, comps := comps.toList.map (fun c => { name := c.name, ports := c.ports, chans := c.chans.toList }),
                          wires := ws, open_ := os, envPorts := es }
    say s!"{file}: manifest {name}: {M.comps.length} components, \
{(M.comps.map (·.chans.length)).foldl (· + ·) 0} channels, {ws.length} wires, {os.length} open, {es.length} environment ports"
    let fs := M.check
    if fs.isEmpty then
      say "  RESULT: MANIFEST OK -- Manifest.check_sound: every channel role exists with its direction and width, \
every wire joins an out channel to an in channel with the same fields and widths, every channel is used once, \
every input is driven, no port is shared"
      if let some out := optOf rest "emit" then
        let ns := (optOf rest "ns").getD s!"AbsManifest.{name}"
        let txt := s!"/- Generated by sym_abstract manifest from {file}: the manifest as a literal, and its checker's
verdict as a kernel-checked theorem (`Manifest.check_sound` on `decide`). -/
import HDLProof.Abstraction.Manifest
open HDLProof.Abstraction

namespace {ns}

def M : Manifest := {Std.Format.pretty (repr M) 100000000}

theorem wf : M.WF := Manifest.check_sound M (by decide)

end {ns}

#print axioms {ns}.wf
"
        IO.FS.writeFile out txt
        say s!"  wrote {out}"
      return 0
    else
      say s!"  RESULT: MANIFEST REFUSED: {fs.length} fault(s)"
      for f in fs do say s!"    {renderFault comps f}"
      return 1

end SymAbstract

def main (args : List String) : IO UInt32 := do
  match args with
  | "manifest" :: file :: rest => SymAbstract.manifestMain file rest
  | _ =>
    IO.eprintln "sym_abstract manifest <file.manifest> [emit:<file.lean>] [ns:<Namespace>]"
    return 2
