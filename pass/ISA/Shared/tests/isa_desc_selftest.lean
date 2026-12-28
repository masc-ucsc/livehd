/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The ISA description format's self-test (run by `isa_desc_selftest.sh`)

`lean --run isa_desc_selftest.lean <fixtures> <out> [print]`, against `formal/lean/.olean-dev`.

1. **The text form**: each fixture text (`toy_isa.sexp`, `toy_mac.sexp`, `toy_clash.sexp`) is the render
   of its Lean term (`LIFT.Desc.Fixture`), and parses back to it; the composed toy reads back too.
2. **Well-formedness**: the toy is well-formed, the extension fits it, and `composeChecked` composes
   them; the clashing module is refused by `clashEncoding`; each mutant of the toy or of the
   extension is refused by the fault named for it (a negative control per check).
3. **Known traces**: each program of `toyPrograms` (assembled in `LIFT.Desc.Fixture`) runs on the
   reference simulator to its committed trace (`<fixtures>/<program>.trace`), on the toy in Lean
   notation, on the toy read from its text, and on the toy with the extension (Lean and text): the
   extension keeps the toy's steps on these programs. `p_mac` runs to `p_mac.trace` with the
   extension and to `p_mac_base.trace` without it. Each program is also written to `<out>/<program>.hex`
   (`$readmemh` words) for `isa_ref_run`, and read back by the image loader to the same trace.

Prints `PASS isa_desc_selftest: <n> checks` or one `FAIL` line per failed check (exit 1). With
`print` it writes each run's trace to `<out>` instead of comparing (to review a new trace).
-/
import LIFT.Desc.Fixture.Toy
import LIFT.Desc.Compose

open LIFT LIFT.Desc LIFT.Desc.Fixture
open LIFT.ISem (Ty)

-- every entry of a literal list is typed, and the heartbeat limit is explicit (descriptions are large terms)
set_option maxHeartbeats 400000

/-! ## Mutants: each must be refused by the fault named -/

def withScalars (d : IsaDesc) (ss : List Scalar) : IsaDesc := { d with state := { d.state with scalars := ss } }
def withFile (d : IsaDesc) (f : RegFile → RegFile) : IsaDesc :=
  { d with state := { d.state with files := d.state.files.map f } }
def withPatterns (d : IsaDesc) (f : List Pattern → List Pattern) : IsaDesc :=
  { d with decode := { d.decode with patterns := f d.decode.patterns } }
def withKinds (d : IsaDesc) (f : List Kind → List Kind) : IsaDesc :=
  { d with sem := { d.sem with kinds := f d.sem.kinds } }
def mapPat (k : String) (f : Pattern → Pattern) (ps : List Pattern) : List Pattern :=
  ps.map fun p => if p.kind == k then f p else p
def mapKind (k : String) (f : Kind → Kind) (ks : List Kind) : List Kind :=
  ks.map fun x => if x.name == k then f x else x

def xtraPattern : Pattern :=
  { kind := "XTRA", parcels := 1, mask := 0xFFFF, bits := 0xE000, fields := [], prio := 0, asm := none }

/-- A mutant: what is wrong, the mutant, the fault that must refuse it. -/
abbrev DMut := String × IsaDesc × String
abbrev MMut := String × Module × String

def fieldOf (n : String) (hi lo : Nat) : Field := { name := n, slices := [((hi, lo) : Nat × Nat)] }
def scalarF (w : Nat) : Scalar := { name := "f", ty := .bv w, reset := 0, shared := false }
def xtraKind : Kind := { name := "XTRA", fields := [], body := .ret }
def callFlags : PExpr := .call "flags" (.cons (.var 0) (.cons (.var 1) .nil))

def descMutants : List DMut :=
  [ (("a state element declared twice",
      withScalars toy (toy.state.scalars ++ [(scalarF 3 : Scalar)]), "dupName") : DMut),
    (("a name the text form cannot carry",
      { toy with config := { toy.config with name := "toy isa" } }, "badName") : DMut),
    (("a register file of width 0", withFile toy fun f => { f with width := 0 }, "zeroWidth") : DMut),
    (("an index map one entry short", withFile toy fun f => { f with map := f.map.dropLast }, "indexMap") : DMut),
    (("an index mapped past the file's size",
      withFile toy fun f => { f with map := f.map.dropLast ++ [(.slot 7 : RegIx)] }, "slotRange") : DMut),
    (("a hard-wired value wider than the file",
      withFile toy fun f => { f with map := .fixed 0x10000 :: f.map.tail }, "valueRange") : DMut),
    (("a length rule of 0 parcels", { toy with decode := { toy.decode with lenDefault := 0 } }, "lengthRule") : DMut),
    (("a 32-bit pattern the length rule calls 16-bit",
      withPatterns toy (mapPat "LIW" fun p => { p with mask := 0x01FF, bits := 0 }), "lengthMismatch") : DMut),
    (("a field outside the word",
      withPatterns toy (mapPat "LI" fun p =>
        { p with fields := [(fieldOf "rd" 11 9 : Field), (fieldOf "imm" 17 10 : Field)] }),
      "fieldOutside") : DMut),
    (("fixed bits outside the mask",
      withPatterns toy (mapPat "RETI" fun p => { p with mask := 0xF000, bits := 0xA001 }), "fixedOutside") : DMut),
    (("a kind without a pattern", withKinds toy (· ++ [(xtraKind : Kind)]), "kindNoPattern") : DMut),
    (("a pattern without a kind", withPatterns toy (· ++ [(xtraPattern : Pattern)]), "patternNoKind") : DMut),
    (("a pattern whose fields are not its kind's",
      withPatterns toy (mapPat "JR" fun p => { p with fields := [(fieldOf "rs2" 8 6 : Field)] }),
      "fieldMismatch") : DMut),
    (("two overlapping patterns at one priority",
      withPatterns toy (mapPat "NOP" fun p => { p with prio := 0 }), "overlap") : DMut),
    (("a body that writes an undeclared state element",
      withKinds toy (mapKind "NOP" fun k => { k with body := .wsreg "g" (.lit 1 0) .ret }), "undeclared") : DMut),
    (("a body that calls an undeclared effect",
      withKinds toy (mapKind "RETI" fun k => { k with body := .eff "rete" .nil (.setpc (.var 0) .ret) }),
      "undeclared") : DMut),
    (("an ill-typed body",
      withKinds toy (mapKind "LI" fun k => { k with body := .wreg "r" (.fld "rd") (.fld "imm") .ret }),
      "illTyped") : DMut),
    (("a helper that calls a helper",
      { toy with sem := { toy.sem with fns := toy.sem.fns.map fun f => { f with body := callFlags } } },
      "fnCalls") : DMut),
    (("two regions that overlap",
      { toy with platform := { toy.platform with regions := toy.platform.regions.map fun r =>
          if r.name == "ctr" then { r with base := 0xFF00 } else r } }, "regionOverlap") : DMut),
    (("a hint naming an undeclared kind",
      { toy with hints := { toy.hints with blockEnds := [("JMP" : String)] } }, "hintName") : DMut) ]

def modMutants : List MMut :=
  [ (("a module declaring the base's flags", { toyMac with scalars := [(scalarF 16 : Scalar)] }, "clashName") : MMut),
    (("a module writing the base's flags (not shared)",
      { toyMac with kinds := toyMac.kinds.map fun k => { k with body := .wsreg "f" (.lit 3 0) k.body } },
      "foreignWrite") : MMut),
    (("a module taking ADD's encoding at ADD's priority", toyClash, "clashEncoding") : MMut),
    (("a module whose illegal encoding takes base words",
      { toyMac with illegal := [({ parcels := 1, mask := 0xF000, bits := 0x1000 } : Enc)] },
      "clashEncoding") : MMut) ]

/-! ## Runs -/

/-- A program run on the toy: its name, its fuel, the interrupt line at the start. -/
abbrev PRun := String × Nat × Bool

/-- The programs run on the toy. -/
def programs : List PRun :=
  [ (("p_arith", 50, false) : PRun), (("p_loop", 50, false) : PRun), (("p_sys", 50, false) : PRun),
    (("p_mem", 50, false) : PRun), (("p_irq", 50, true) : PRun), (("p_illegal", 50, false) : PRun),
    (("p_nopattern", 50, false) : PRun), (("p_fetchfault", 50, false) : PRun), (("p_jump", 50, false) : PRun) ]

/-- A run: the program, its trace file, the description's name, the description, the fuel, the
interrupt line at the start. -/
abbrev RunSpec := String × String × String × IsaDesc × Nat × Bool

def startState (d : IsaDesc) (img : HDLProof.Run.Image) (irq : Bool) : MState :=
  let s := d.load img
  if irq then { s with scal := upd s.scal "irq" (.bv 1 1) } else s

def traceText (d : IsaDesc) (img : HDLProof.Run.Image) (fuel : Nat) (irq : Bool) : String :=
  "\n".intercalate (d.trace fuel (startState d img irq)) ++ "\n"

def main (args : List String) : IO UInt32 := do
  let fx := System.FilePath.mk (args.headD ".")
  let out := System.FilePath.mk (args.getD 1 ".")
  let printTo := if args.getD 2 "" == "print" then some out else none
  let checks ← IO.mkRef 0
  let fails ← IO.mkRef 0
  let check (ok : Bool) (what : String) : IO Unit := do
    checks.modify (· + 1)
    unless ok do
      fails.modify (· + 1)
      IO.println s!"FAIL {what}"
  -- 1. the text form
  let texts : List (String × String) := [(("toy_isa.sexp", toy.render) : String × String),
    (("toy_mac.sexp", toyMac.render) : String × String), (("toy_clash.sexp", toyClash.render) : String × String)]
  for (file, txt) in texts do
    let t ← IO.FS.readFile (fx / file)
    check (t == txt) s!"{file} is not the render of its Lean term"
  let toyT ← match IsaDesc.parse (← IO.FS.readFile (fx / "toy_isa.sexp")) with
    | .ok d => pure d
    | .error e => throw (IO.userError s!"toy_isa.sexp: {e}")
  let macT ← match Module.parse (← IO.FS.readFile (fx / "toy_mac.sexp")) with
    | .ok m => pure m
    | .error e => throw (IO.userError s!"toy_mac.sexp: {e}")
  let clashT ← match Module.parse (← IO.FS.readFile (fx / "toy_clash.sexp")) with
    | .ok m => pure m
    | .error e => throw (IO.userError s!"toy_clash.sexp: {e}")
  check (toyT == toy) "toy_isa.sexp does not parse to the toy"
  check (macT == toyMac) "toy_mac.sexp does not parse to the extension"
  check (clashT == toyClash) "toy_clash.sexp does not parse to the clashing module"
  check (IsaDesc.parse? toyWithMac.render == some toyWithMac) "the composed toy's text does not read back"
  -- a text with an unbalanced list, and a text with a wrong keyword, are refused
  check ((IsaDesc.parse ((toy.render.dropEnd 2).toString)).toOption.isNone) "a truncated text is accepted"
  check ((IsaDesc.parse (toy.render.replace "(reset-pc" "(reset-pcx")).toOption.isNone) "a misspelt keyword is accepted"
  -- 2. well-formedness
  check (decide toy.WF) "the toy is not well-formed"
  check (decide (toyMac.OK toy)) "the extension clashes with the toy"
  check (match composeChecked toy toyMac with | .ok d => d == toyWithMac | .error _ => false)
    "composeChecked does not compose the extension"
  match composeChecked toyT clashT with
  | .ok _ => check false "the clashing module is composed"
  | .error fs =>
    check (fs.any (·.name == "clashEncoding")) "the clashing module is refused, but not for its encoding"
    IO.println s!"refused as expected (the clashing module): {(fs.headD .lengthRule).render}"
  for (what, d, name) in descMutants do
    let fs := d.faults
    match fs.find? (·.name == name) with
    | some f => IO.println s!"refused as expected ({what}): {f.render}"
    | none => check false s!"{what}: not refused by {name} (faults: {fs.map Fault.name})"
    checks.modify (· + 1)
  for (what, m, name) in modMutants do
    match composeChecked toy m with
    | .ok _ => check false s!"{what}: composed"
    | .error fs =>
      match fs.find? (·.name == name) with
      | some f => IO.println s!"refused as expected ({what}): {f.render}"
      | none => check false s!"{what}: not refused by {name} (faults: {fs.map Fault.name})"
      checks.modify (· + 1)
  -- 3. known traces
  let descs : List (String × IsaDesc) :=
    [(("toy", toy) : String × IsaDesc), (("toy (text)", toyT) : String × IsaDesc),
     (("toy+mac", toyWithMac) : String × IsaDesc), (("toy+mac (text)", compose toyT macT) : String × IsaDesc)]
  let runs : List RunSpec := programs.flatMap (fun (p, fuel, irq) => descs.map fun (dn, d) => (p, p, dn, d, fuel, irq)) ++
    [(("p_mac", "p_mac", "toy+mac", toyWithMac, 50, false) : RunSpec),
     (("p_mac", "p_mac", "toy+mac (text)", compose toyT macT, 50, false) : RunSpec),
     (("p_mac", "p_mac_base", "toy", toy, 30, false) : RunSpec),
     (("p_mac", "p_mac_base", "toy (text)", toyT, 30, false) : RunSpec)]
  for (p, segs) in toyPrograms do
    IO.FS.writeFile (out / s!"{p}.hex") (progHex segs)
  for (prog, tr, dn, d, fuel, irq) in runs do
    let segs := ((toyPrograms.find? (·.1 == prog)).map (·.2)).getD []
    let got := traceText d (progImage segs) fuel irq
    match printTo with
    | some dir => IO.FS.writeFile (dir / s!"{tr}.trace") got
    | none =>
      let want ← IO.FS.readFile (fx / s!"{tr}.trace")
      check (got == want) s!"{prog} on {dn}: the trace is not {tr}.trace"
      -- the same program through its hex file and the image loader
      let img ← HDLProof.Run.loadImage (out / s!"{prog}.hex").toString none (d.decode.parcel / 8) false
      check (traceText d img fuel irq == want) s!"{prog} on {dn} from its hex file: the trace is not {tr}.trace"
  let n ← checks.get
  let f ← fails.get
  if printTo.isSome then
    IO.println s!"traces written ({runs.length} runs)"
    return 0
  if f == 0 then
    let refusals := descMutants.length + modMutants.length + 1
    IO.println s!"PASS isa_desc_selftest: {n} checks ({refusals} refusals, {runs.length} runs)"
    return 0
  else
    IO.println s!"FAIL isa_desc_selftest: {f} of {n} checks failed"
    return 1
