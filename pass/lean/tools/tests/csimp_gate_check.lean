/-
# Every `@[csimp]` theorem of the library has an axiom-gate line

    LEAN_PATH=<oleans> lean --run csimp_gate_check.lean DIR=PREFIX...

A `@[csimp]` theorem `@f = @g` makes the compiler emit `g` wherever compiled code calls `f`, so the
compiled simulators run `g` on the strength of that theorem alone. Its only guard is an
`#audit_axioms` line in a module `.build-proj.sh` builds (`Projection/AxiomGate`: the build fails on
any axiom beyond `propext`, `Classical.choice`, `Quot.sound`). This check fails when a `@[csimp]`
theorem has no such line.

Each `DIR=PREFIX` names the modules `DIR/PREFIX.lean` and `DIR/PREFIX/**.lean` (the library:
`formal/lean=LeanSemanticPrimitives` and `pass/lean/tools=HDLProof`). A module counts when its
`.olean` is on `LEAN_PATH`, i.e. when the build built it. Lean answers both sides:

  * the theorems: every built module is imported, and the `@[csimp]` theorems each one declares
    (global or `scoped`, however the attribute is written: `@[csimp]`, `@[simp, csimp]` over two
    lines, `attribute [csimp] X`) are read from the `csimp` extension's entries for that module
    (`Lean.Compiler.CSimp.ext`);
  * the gate lines: every built module's `#audit_axioms X` command is parsed with Lean's parser,
    after Lean's own elaboration of the file's `namespace`, `section`, `end`, `open`, `export` and
    `set_option` commands (and `open ... in`), and `X` is resolved as the gate resolves it
    (`realizeGlobalConstWithInfos`), keeping only constants the file's own imports reach. A file
    the whole library's syntax does not parse (another module's token) is read again with the
    module's own imports. Only `#audit_axioms` counts; `#audit_axioms_native` admits native
    axioms and does not.

It also fails on what it cannot see: a `local csimp` (no import shows it), a module the build does
not build whose text names `csimp` outside comments, and an `#audit_axioms` line it cannot
resolve.

Prints `gated <theorem> at <file>:<line>` for each theorem, one line per problem (`MISSING`,
`LOCAL`, `UNBUILT`, `UNRESOLVED`), then `PASS csimp_gate: ...` (exit 0) or
`FAIL csimp_gate: ...` (exit 1). The quick tier runs it through `csimp_gate_check.sh`, which first
runs it on the negative control `fixtures/csimp_gate_check_test/CsimpGateControl.lean`.
-/
import Lean

open Lean Elab Command System

namespace CsimpGateCheck

/-- A source module: its name, its file, the file as printed (`PREFIX/...`). -/
structure Src where
  mod  : Name
  path : FilePath
  shown : String

/-- The `.lean` files below `d`, as modules under `pre`. -/
partial def walk (d : FilePath) (pre : Name) (shown : String) : IO (Array Src) := do
  let mut out := #[]
  for e in ← d.readDir do
    if ← e.path.isDir then
      out := out ++ (← walk e.path (pre.str e.fileName) s!"{shown}/{e.fileName}")
    else if e.path.extension == some "lean" then
      let stem := (e.path.fileStem.getD e.fileName)
      out := out.push { mod := pre.str stem, path := e.path, shown := s!"{shown}/{e.fileName}" }
  return out

/-- The modules of one `DIR=PREFIX` root, sorted by name. -/
def sources (root : String) : IO (Array Src) := do
  let (dir, pre) ← match root.splitOn "=" with
    | [d, p] => pure ((d : FilePath), p)
    | _ => throw <| IO.userError s!"a root is DIR=PREFIX, not '{root}'"
  let mut out := #[]
  let top := dir / s!"{pre}.lean"
  if ← top.pathExists then
    out := out.push { mod := Name.mkSimple pre, path := top, shown := s!"{pre}.lean" }
  if ← (dir / pre).isDir then
    out := out ++ (← walk (dir / pre) (Name.mkSimple pre) pre)
  if out.isEmpty then throw <| IO.userError s!"no .lean file under '{root}'"
  return out.qsort (fun a b => a.mod.toString < b.mod.toString)

/-- The text with its comments (`--` to the end of the line, nested `/- -/`) replaced by spaces. -/
partial def stripComments (cs : List Char) : List Char :=
  go cs 0 []
where
  go : List Char → Nat → List Char → List Char
    | [], _, acc => acc.reverse
    | '/' :: '-' :: r, d, acc => go r (d + 1) (' ' :: acc)
    | '-' :: '/' :: r, d + 1, acc => go r d (' ' :: acc)
    | '-' :: '-' :: r, 0, acc => go (r.dropWhile (· != '\n')) 0 (' ' :: acc)
    | c :: r, 0, acc => go r 0 (c :: acc)
    | _ :: r, d + 1, acc => go r (d + 1) acc

/-- The words of a text, split at blanks and the attribute brackets' `[`, `]` and `,`. -/
def words (cs : List Char) : List String :=
  let sep (c : Char) := c.isWhitespace || c == '[' || c == ']' || c == ','
  let (ws, cur) := cs.foldl (fun (ws, cur) c =>
    if sep c then (if cur.isEmpty then (ws, cur) else (String.ofList cur.reverse :: ws, []))
    else (ws, c :: cur)) (([] : List String), ([] : List Char))
  (if cur.isEmpty then ws else String.ofList cur.reverse :: ws).reverse

/-- `local csimp` written as an attribute, outside comments. -/
def hasLocalCsimp (ws : List String) : Bool :=
  (ws.zip ws.tail).any fun (a, b) => a == "local" && b == "csimp"

/-- The modules `mod` reaches by its imports, `mod` included. -/
partial def closure (env : Environment) (mod : Name) : NameSet :=
  go [mod] {}
where
  go : List Name → NameSet → NameSet
    | [], s => s
    | m :: r, s =>
      if s.contains m then go r s else
      let imps := match env.getModuleIdx? m with
        | some i => (env.header.moduleData[i.toNat]!.imports.map (·.module)).toList
        | none => []
      go (imps ++ r) (s.insert m)

/-- One `#audit_axioms` (or `#audit_axioms_native`) line, resolved. -/
structure Line where
  native : Bool
  ident  : String
  line   : Nat
  consts : List Name

def auditKind : Name := `Projection.AxiomGate.auditAxioms
def auditNativeKind : Name := `Projection.AxiomGate.auditAxiomsNative

/-- The commands that change how a later name resolves; they are elaborated, the rest skipped. -/
def scopeKinds : List SyntaxNodeKind :=
  [``Lean.Parser.Command.namespace, ``Lean.Parser.Command.section, ``Lean.Parser.Command.end,
   ``Lean.Parser.Command.open, ``Lean.Parser.Command.export, ``Lean.Parser.Command.set_option]

/-- The gate lines of one command, elaborating it first when it is a scope command. -/
partial def visit (fm : FileMap) (visible : Name → Bool) (cmd : Syntax) :
    CommandElabM (Array Line) := do
  let k := cmd.getKind
  if k == auditKind || k == auditNativeKind then
    let id := cmd[1]
    let cs ← try liftCoreM (realizeGlobalConstWithInfos id) catch _ => pure []
    let line := (fm.toPosition (cmd.getPos?.getD 0)).line
    return #[{ native := k == auditNativeKind, ident := id.getId.toString, line,
               consts := cs.filter visible }]
  else if k == ``Lean.Parser.Command.in then
    -- `c₁ in c₂` is `section c₁ c₂ end`
    elabCommand (← `(command| section))
    let a ← visit fm visible cmd[0]
    let b ← visit fm visible cmd[2]
    elabCommand (← `(command| end))
    return a ++ b
  else if scopeKinds.contains k then
    elabCommand cmd
    return #[]
  else
    return #[]

/-- The gate lines of one module's source, and how many errors reading it gave. -/
def auditLines (env : Environment) (s : Src) (text : String) : IO (Array Line × Nat × String) := do
  let ictx := Parser.mkInputContext text s.path.toString
  let (_, ps0, msgs0) ← Parser.parseHeader ictx
  let env := env.setMainModule s.mod
  let reach := closure env s.mod
  let visible (c : Name) : Bool := match env.getModuleIdxFor? c with
    | some i => reach.contains env.header.moduleNames[i.toNat]!
    | none => true
  let ctx : Command.Context :=
    { fileName := s.path.toString, fileMap := ictx.fileMap, snap? := none, cancelTk? := none }
  let mut cs := Command.mkState env msgs0 {}
  let mut ps := ps0
  let mut out := #[]
  repeat
    let scope := cs.scopes.head!
    let pmctx : Parser.ParserModuleContext :=
      { env := cs.env, options := scope.opts, currNamespace := scope.currNamespace,
        openDecls := scope.openDecls }
    let (cmd, ps', msgs) := Parser.parseCommand ictx pmctx ps cs.messages
    ps := ps'
    cs := { cs with messages := msgs }
    if Parser.isTerminalCommand cmd then break
    match ← EIO.toIO' (((visit ictx.fileMap visible cmd) { ctx with cmdPos := cmd.getPos?.getD 0 }).run cs) with
    | .ok (ls, cs') => out := out ++ ls; cs := cs'
    | .error _ => pure ()
  let errs := cs.messages.toList.filter (·.severity == .error)
  let first ← match errs.head? with
    | some m => m.toString
    | none => pure ""
  return (out, errs.length, first)

def main (args : List String) : IO UInt32 := do
  if args.isEmpty then
    IO.eprintln "usage: lean --run csimp_gate_check.lean DIR=PREFIX..."
    return 2
  initSearchPath (← findSysroot)
  let sp ← searchPathRef.get
  let mut built : Array Src := #[]
  let mut unbuilt : Array Src := #[]
  for r in args do
    for s in ← sources r do
      if (← sp.findModuleWithExt "olean" s.mod).isSome then built := built.push s
      else unbuilt := unbuilt.push s
  let mut problems := 0
  -- what no import shows: a module the build skips that names csimp, a `local csimp`
  let mut texts : Array String := #[]
  for s in unbuilt do
    let text ← IO.FS.readFile s.path
    if (words (stripComments text.toList)).any (fun w => (w.splitOn "csimp").length > 1) then
      IO.println s!"UNBUILT {s.shown}: the build does not build it and it names csimp; build it \
        (a root of .build-proj.sh) so that its @[csimp] theorems are checked"
      problems := problems + 1
  for s in built do
    let text ← IO.FS.readFile s.path
    texts := texts.push text
    if (text.splitOn "csimp").length > 1 && hasLocalCsimp (words (stripComments text.toList)) then
      IO.println s!"LOCAL {s.shown}: a `local csimp` attribute, which no import shows; make it \
        global and gate it"
      problems := problems + 1
  -- the theorems: every built module imported, with the extensions' states (the parser's, the
  -- namespaces', the csimp entries, ...) loaded as the frontend loads them
  unsafe enableInitializersExecution
  let env ← importModules (built.map fun s => { module := s.mod }) {} (loadExts := true)
  let lib : NameSet := built.foldl (fun n s => n.insert s.mod) {}
  let mut thms : Array (Name × Name) := #[]
  for h : i in [0:env.header.moduleNames.size] do
    let m := env.header.moduleNames[i]
    if lib.contains m then
      for e in Compiler.CSimp.ext.ext.getModuleEntries env (i : Nat) do
        let a := match e with
          | .global a => a
          | .scoped _ a => a
        thms := thms.push (a.thmName, m)
  thms := thms.qsort (fun a b => a.1.toString < b.1.toString)
  -- the gate lines
  let mut gate : NameMap String := {}
  let mut gateNative : NameMap String := {}
  let mut nlines := 0
  let mut nfiles := 0
  for h : k in [0:built.size] do
    let s := built[k]
    let text := texts[k]!
    if (text.splitOn "#audit_axioms").length ≤ 1 then continue
    let mut (ls, nerr, first) ← auditLines env s text
    if nerr > 0 then
      -- the whole library's syntax can break a file its own imports parse (a token another module
      -- declares, such as ReifyGen's `as`): read it again with only what the module itself sees
      unsafe enableInitializersExecution  -- each import turns it off again
      let own ← importModules #[{ module := s.mod }] {} (loadExts := true)
      (ls, nerr, first) ← auditLines own s text
    nfiles := nfiles + 1
    if nerr > 0 then
      IO.println s!"note {s.shown}: {nerr} errors reading it with its own imports (local \
        notation?), the first: {first.trimAscii}"
    for l in ls do
      nlines := nlines + 1
      if l.consts.isEmpty then
        IO.println s!"UNRESOLVED {s.shown}:{l.line}: `{l.ident}` does not resolve here"
        problems := problems + 1
      for c in l.consts do
        if l.native then
          gateNative := gateNative.insert c s!"{s.shown}:{l.line}"
        else if !gate.contains c then
          gate := gate.insert c s!"{s.shown}:{l.line}"
  let mut missing := 0
  for (t, m) in thms do
    match gate.find? t with
    | some at_ => IO.println s!"gated {t} at {at_}"
    | none =>
      let why := match gateNative.find? t with
        | some at_ => s!" (only #audit_axioms_native, at {at_}, which admits native axioms)"
        | none => ""
      IO.println s!"MISSING {t} ({m}): no #audit_axioms line{why}"
      missing := missing + 1
  problems := problems + missing
  let mods := (thms.map (·.2)).foldl (fun n m => n.insert m) ({} : NameSet)
  let summary := s!"{thms.size} @[csimp] theorems in {mods.size} of {built.size} built modules \
    ({unbuilt.size} not built), {nlines} gate lines in {nfiles} files"
  if problems == 0 then
    IO.println s!"PASS csimp_gate: {summary}; every @[csimp] theorem has an #audit_axioms line"
    return 0
  else
    IO.println s!"FAIL csimp_gate: {summary}; {missing} without an #audit_axioms line, \
      {problems} problems in all"
    return 1

end CsimpGateCheck

def main (args : List String) : IO UInt32 := CsimpGateCheck.main args
