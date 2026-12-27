/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# isa_ref_run: the reference simulator of an ISA description

    isa_ref_run <description> [<module>...] <program> [fuel:N] [set:<name>=<value>]...

Reads an ISA description in its text form (`LIFT/Desc/Text.lean`, `pass/ISA/formats/isa_desc.md`),
composes the extension modules given after it, in order (`composeChecked`: a module that clashes,
or a composed description that is not well-formed, is refused with its faults), and runs the program
on the description's meaning (`IsaDesc.step`, `LIFT/Desc/Meaning.lean`) through the engine interface
(`IsaDesc.engine`, `IsaEngine.logRun`).

- `<description>`, `<module>`: text files (`(isa ...)`, `(module ...)`). The description alone must
  be well-formed too.
- `<program>`: a `.hex` file (`$readmemh` words of one parcel each, `@` gives a word address), a
  `.bin` file (loaded at the reset pc), or an ELF file. Every byte the program does not set reads 0.
- `fuel:N`: at most `N` steps (default 100000).
- `set:<name>=<value>`: a named state element's value at the start (default: its reset value).

Output: one commit-log line per step (`IsaDesc.commitLine`: the pc, the word and kind or what
happened, the writes in order, the trap taken), then `stop done exit=<code>` or `stop fuel`: the
same text as `IsaDesc.trace`. Exit 0 when the program ended by the exit device, 1 when the fuel ran
out, 2 on a usage, file, text or well-formedness error.
-/
import LIFT.Desc.Text
import LIFT.Desc.WF
import LIFT.Desc.Meaning

open LIFT LIFT.Desc

def usage : String :=
  "usage: isa_ref_run <description> [<module>...] <program> [fuel:N] [set:<name>=<value>]..."

def fail2 (msg : String) : IO UInt32 := do
  IO.eprintln msg
  return 2

def faultLines (fs : List Fault) : String := "\n".intercalate (fs.map fun f => "  " ++ f.render)

def main (args : List String) : IO UInt32 := do
  let opts := args.filter fun a => a.startsWith "fuel:" || a.startsWith "set:"
  let files := args.filter fun a => !(a.startsWith "fuel:" || a.startsWith "set:")
  if files.length < 2 then return ← fail2 usage
  let fuel ← match (opts.find? (·.startsWith "fuel:")).map (·.drop 5 |>.toString.toNat?) with
    | none => pure 100000
    | some (some n) => pure n
    | some none => return ← fail2 s!"isa_ref_run: fuel: needs a number\n{usage}"
  let descFile := files.head!
  let modFiles := (files.drop 1).dropLast
  let progFile := files.getLast!
  let rd (f : String) : IO (Except String String) := do
    try pure (.ok (← IO.FS.readFile f)) catch e => pure (.error s!"{f}: {e}")
  let d ← match ← rd descFile with
    | .error e => return ← fail2 s!"isa_ref_run: {e}"
    | .ok t => match IsaDesc.parse t with
      | .ok d => pure d
      | .error e => return ← fail2 s!"isa_ref_run: {descFile}: {e}"
  if !d.faults.isEmpty then
    return ← fail2 s!"isa_ref_run: {descFile}: the description is not well-formed:\n{faultLines d.faults}"
  let mut d := d
  for mf in modFiles do
    let m ← match ← rd mf with
      | .error e => return ← fail2 s!"isa_ref_run: {e}"
      | .ok t => match Module.parse t with
        | .ok m => pure m
        | .error e => return ← fail2 s!"isa_ref_run: {mf}: {e}"
    match composeChecked d m with
    | .ok d' => d := d'
    | .error fs => return ← fail2 s!"isa_ref_run: {mf}: the module is refused:\n{faultLines fs}"
  let img ← try HDLProof.Run.loadImage progFile (some d.platform.resetPc) (d.decode.parcel / 8) false
    catch e => return ← fail2 s!"isa_ref_run: {e}"
  let mut s := d.engine.load img none
  for o in opts.filter (·.startsWith "set:") do
    match (o.drop 4).toString.splitOn "=" with
    | [n, v] =>
      match d.scalar? n, v.toNat? with
      | some sc, some k => s := { s with scal := upd s.scal n (Scalar.resetVal { sc with reset := k }) }
      | none, _ => return ← fail2 s!"isa_ref_run: {o}: no state element {n}"
      | _, none => return ← fail2 s!"isa_ref_run: {o}: not a number"
    | _ => return ← fail2 s!"isa_ref_run: {o}: expected set:<name>=<value>"
  let ((s', st, _), _) ← d.engine.logRun IO.println s fuel
  IO.println (stopLine s' st)
  return if st == .done then 0 else 1
