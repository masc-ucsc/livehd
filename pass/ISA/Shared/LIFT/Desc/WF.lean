/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the well-formedness check of an ISA description and of an extension module

`IsaDesc.faults d` lists what is wrong with a description, each fault named (`Fault`, whose
constructor name `Fault.name` gives). `IsaDesc.WF d` is `d.faults = []`: decidable, so `decide`
checks it in the kernel on a fixed description. The checks:

| fault | the check |
|---|---|
| `badName` | every declared name is non-empty and made of letters, digits, `_`, `.` and `-` (what the text form carries) |
| `dupName` | no name is declared twice in one namespace (state: files and elements together; spaces; effects; helpers; kinds; causes; hooks; configuration entries; regions; modules; a kind's or a pattern's fields) |
| `zeroWidth` | the register and address widths, every file's width and size, every element's, space's, entry's and field's width, and the cause width are positive; the parcel is a positive multiple of 8 |
| `indexMap`, `slotRange`, `valueRange` | every index map has one entry per index (total), maps to a slot below the file's size or to a value of the file's width; reset values, entries' values and the reset pc fit their widths |
| `lengthRule`, `lengthMismatch` | every length is positive; every pattern's fixed bits on the first parcel give its length by the length rule |
| `fieldOutside`, `fixedOutside` | every field slice and every fixed bit is inside the word |
| `kindNoPattern`, `patternNoKind`, `fieldMismatch` | every kind has a pattern, every pattern a kind (with its body), with the same fields |
| `overlap` | two patterns that match a common word have different priorities |
| `undeclared` | every name a body, helper, effect, update, hook, trap entry, region or the control part uses is declared (every effect names declared state) |
| `illTyped` | every body, helper, effect, update, hook condition and the trap vector passes ISem+'s type check |
| `fnCalls` | a helper's body calls no helper |
| `regionOverlap` | no two regions of one space overlap |
| `hintName` | every hint names a declared element, region or kind |

`Module.faults d m` lists a module's clashes with its base `d`:

| fault | the check |
|---|---|
| `clashName` | the module declares no name the base declares in the same namespace (and is not composed in already) |
| `clashEncoding` | no module pattern matches a word a base pattern matches with the same priority (no priority given), and no module illegal encoding takes a base pattern's word |
| `foreignWrite` | the module's kinds, effects and hooks write only state the module declares or the base shares, and call only effects the module declares or the base shares |

`composeChecked d m` composes only when the module has no clash and the composed description is
well-formed; otherwise it returns the faults.
-/
import LIFT.Desc.Parts

namespace LIFT.Desc

open LIFT.ISem (Ty)

/-! ## Faults -/

inductive Fault where
  | badName (name : String)
  | dupName (ns name : String)
  | zeroWidth (what name : String)
  | indexMap (file : String)
  | slotRange (file : String) (idx : Nat)
  | valueRange (what name : String)
  | lengthRule
  | lengthMismatch (kind : String)
  | fieldOutside (kind field : String)
  | fixedOutside (kind : String)
  | kindNoPattern (kind : String)
  | patternNoKind (kind : String)
  | fieldMismatch (kind : String)
  | overlap (kind₁ kind₂ : String)
  | undeclared (r : Ref) (ctx : String)
  | illTyped (ctx : String)
  | fnCalls (fn : String)
  | regionOverlap (r₁ r₂ : String)
  | hintName (name : String)
  | clashName (name : String)
  | clashEncoding (modKind baseKind : String)
  | foreignWrite (ctx name : String)
  deriving DecidableEq, Repr

/-- The fault's name (its constructor's). -/
def Fault.name : Fault → String
  | .badName .. => "badName" | .dupName .. => "dupName" | .zeroWidth .. => "zeroWidth"
  | .indexMap .. => "indexMap" | .slotRange .. => "slotRange" | .valueRange .. => "valueRange"
  | .lengthRule => "lengthRule" | .lengthMismatch .. => "lengthMismatch"
  | .fieldOutside .. => "fieldOutside" | .fixedOutside .. => "fixedOutside"
  | .kindNoPattern .. => "kindNoPattern" | .patternNoKind .. => "patternNoKind"
  | .fieldMismatch .. => "fieldMismatch" | .overlap .. => "overlap" | .undeclared .. => "undeclared"
  | .illTyped .. => "illTyped" | .fnCalls .. => "fnCalls" | .regionOverlap .. => "regionOverlap"
  | .hintName .. => "hintName" | .clashName .. => "clashName" | .clashEncoding .. => "clashEncoding"
  | .foreignWrite .. => "foreignWrite"

def Ref.render : Ref → String
  | .param n => s!"configuration entry {n}" | .scalar n => s!"state element {n}"
  | .file n => s!"register file {n}" | .fn n => s!"helper {n}" | .eff n => s!"effect {n}"
  | .space n => s!"address space {n}" | .cause n => s!"cause {n}" | .field n => s!"field {n}"

/-- The fault as one line: its name, then what is wrong. -/
def Fault.render (f : Fault) : String :=
  f.name ++ ": " ++ match f with
  | .badName n => s!"the name `{n}` is empty or has a character the text form cannot carry"
  | .dupName ns n => s!"{n} is declared twice ({ns})"
  | .zeroWidth w n => s!"the {w} of {n} must be positive"
  | .indexMap f => s!"the index map of register file {f} does not have one entry per index"
  | .slotRange f i => s!"index {i} of register file {f} maps to a slot past its size"
  | .valueRange w n => s!"the {w} of {n} does not fit its width"
  | .lengthRule => "a length rule gives 0 parcels"
  | .lengthMismatch k => s!"the length rule does not give the length of a pattern of {k}"
  | .fieldOutside k fl => s!"field {fl} of a pattern of {k} is outside the instruction word"
  | .fixedOutside k => s!"fixed bits of {k} are outside the instruction word or the mask"
  | .kindNoPattern k => s!"kind {k} has no decode pattern"
  | .patternNoKind k => s!"a decode pattern names kind {k}, which has no body"
  | .fieldMismatch k => s!"a pattern of {k} does not have the kind's fields"
  | .overlap a b => s!"patterns of {a} and {b} overlap with the same priority"
  | .undeclared r c => s!"{c} uses {r.render}, which is not declared"
  | .illTyped c => s!"{c} fails the type check"
  | .fnCalls fn => s!"the body of helper {fn} calls a helper"
  | .regionOverlap a b => s!"regions {a} and {b} overlap"
  | .hintName n => s!"a hint names {n}, which is not declared"
  | .clashName n => s!"the module declares {n}, which the base declares"
  | .clashEncoding m b => s!"the module's {m} takes words of the base's {b}, and no priority orders them"
  | .foreignWrite c n => s!"the module's {c} writes or calls {n}, which the module does not own and the base does not share"

/-! ## Helpers -/

def nameChar (c : Char) : Bool := c.isAlphanum || c == '_' || c == '.' || c == '-'

def goodName (n : String) : Bool := !n.isEmpty && n.toList.all nameChar

/-- The names that occur more than once. -/
def dups : List String → List String
  | [] => []
  | x :: xs => (if xs.contains x then [x] else []) ++ dups xs

/-- The pairs of a list, each once, in order. -/
def pairs {α : Type} : List α → List (α × α)
  | [] => []
  | x :: xs => xs.map (x, ·) ++ pairs xs

def check (b : Bool) (f : Fault) : List Fault := if b then [] else [f]

/-- The `undeclared` faults of a list of references. -/
def IsaDesc.refFaults (d : IsaDesc) (ctx : String) (rs : List Ref) : List Fault :=
  (rs.filter (!d.declares ·)).map (Fault.undeclared · ctx)

def Upd.wt (D : Decls) (Γ : List Ty) : Upd → Bool
  | .sreg n v =>
    match D.scalars.lookup n with
    | some t => v.hasTy D [] Γ t
    | none => false
  | .reg f i v =>
    match D.files.lookup f with
    | some (iw, w) => i.hasTy D [] Γ (.bv iw) && v.hasTy D [] Γ (.bv w)
    | none => false

def _root_.LIFT.ISem.Ty.fits (t : Ty) (v : Nat) : Bool :=
  match t with
  | .bv w => v < 2 ^ w
  | .bool => v < 2

def _root_.LIFT.ISem.Ty.pos (t : Ty) : Bool :=
  match t with
  | .bv w => 0 < w
  | .bool => true

def Pattern.overlaps (p q : Pattern) : Bool :=
  p.parcels == q.parcels && (p.mask &&& q.mask &&& (p.bits ^^^ q.bits)) == 0

def Enc.overlapsP (e : Enc) (q : Pattern) : Bool :=
  e.parcels == q.parcels && (e.mask &&& q.mask &&& (e.bits ^^^ q.bits)) == 0

/-- The length every word a pattern matches has by the length rule, when the pattern's fixed bits
on the first parcel decide it. -/
def Decode.lenFixed (dc : Decode) (p : Pattern) : Option Nat :=
  go dc.lenRules
where
  go : List LenRule → Option Nat
  | [] => some dc.lenDefault
  | r :: rs =>
    let pm := p.mask % 2 ^ dc.parcel
    if r.mask &&& pm != r.mask then none
    else if p.bits &&& r.mask == r.bits then some r.parcels
    else go rs

def Field.width (f : Field) : Nat := (f.slices.map fun (h, l) => h + 1 - l).foldl (· + ·) 0

/-! ## The description's checks -/

/-- Every name a description declares, with its namespace. -/
def IsaDesc.names (d : IsaDesc) : List (String × String) :=
  [("isa", d.config.name)] ++ d.config.exts.map ("module", ·) ++ d.config.params.map (("param", ·.name)) ++
  d.state.files.map (("state", ·.name)) ++ d.state.scalars.map (("state", ·.name)) ++
  d.state.spaces.map (("space", ·.name)) ++ d.state.effs.map (("effect", ·.name)) ++
  d.sem.kinds.map (("kind", ·.name)) ++ d.sem.fns.map (("fn", ·.name)) ++
  d.control.causes.map (("cause", ·.name)) ++ d.control.hooks.map (("hook", ·.name)) ++
  d.platform.regions.map (("region", ·.name))

def IsaDesc.nameFaults (d : IsaDesc) : List Fault :=
  let ns := d.names
  let fieldNames := d.sem.kinds.flatMap (fun k => k.fields.map (·.1)) ++
    d.decode.patterns.flatMap (fun p => p.fields.map (·.name))
  ((ns.map (·.2) ++ fieldNames).filter (!goodName ·)).map .badName ++
  (["isa", "module", "param", "state", "space", "effect", "kind", "fn", "cause", "hook", "region"].flatMap
    fun n => (dups ((ns.filter (·.1 == n)).map (·.2))).map (.dupName n)) ++
  d.sem.kinds.flatMap (fun k => (dups (k.fields.map (·.1))).map (.dupName s!"fields of {k.name}")) ++
  d.decode.patterns.flatMap (fun p => (dups (p.fields.map (·.name))).map (.dupName s!"fields of {p.kind}"))

def IsaDesc.widthFaults (d : IsaDesc) : List Fault :=
  check (0 < d.config.regWidth) (.zeroWidth "register width" d.config.name) ++
  check (0 < d.config.addrWidth) (.zeroWidth "address width" d.config.name) ++
  check (0 < d.control.causeWidth) (.zeroWidth "cause width" d.config.name) ++
  check (0 < d.decode.parcel && d.decode.parcel % 8 == 0) (.zeroWidth "parcel" d.config.name) ++
  d.config.params.flatMap (fun (p : Param) => check (0 < p.width) (.zeroWidth "width" p.name) ++
    check (p.value < 2 ^ p.width) (.valueRange "value" p.name)) ++
  d.state.files.flatMap (fun (f : RegFile) => check (0 < f.width) (.zeroWidth "width" f.name) ++
    check (0 < f.size) (.zeroWidth "size" f.name)) ++
  d.state.scalars.flatMap (fun (s : Scalar) => check s.ty.pos (.zeroWidth "width" s.name) ++
    check (s.ty.fits s.reset) (.valueRange "reset value" s.name)) ++
  d.state.spaces.flatMap (fun (s : Space) => check (0 < s.addrWidth) (.zeroWidth "address width" s.name)) ++
  d.decode.patterns.flatMap (fun (p : Pattern) => p.fields.flatMap fun (f : Field) => check (0 < f.width) (.zeroWidth "width" f.name)) ++
  check (d.platform.resetPc < 2 ^ d.config.addrWidth) (.valueRange "reset pc" d.config.name)

def IsaDesc.fileFaults (d : IsaDesc) : List Fault :=
  d.state.files.flatMap fun (f : RegFile) =>
    check (f.map.length == 2 ^ f.idxWidth) (.indexMap f.name) ++
    (f.map.zipIdx.flatMap fun (e, i) =>
      match e with
      | .slot k => check (k < f.size) (.slotRange f.name i)
      | .fixed v => check (v < 2 ^ f.width) (.valueRange s!"hard-wired value of index {i}" f.name))

def IsaDesc.decodeFaults (d : IsaDesc) : List Fault :=
  let dc := d.decode
  let pats := dc.patterns
  check (dc.lenDefault != 0 && dc.lenRules.all (·.parcels != 0)) .lengthRule ++
  pats.flatMap (fun (p : Pattern) =>
    let wbits := p.parcels * dc.parcel
    check (p.parcels != 0 && dc.lenFixed p == some p.parcels) (.lengthMismatch p.kind) ++
    check (p.mask < 2 ^ wbits && p.bits &&& p.mask == p.bits) (.fixedOutside p.kind) ++
    p.fields.flatMap (fun (f : Field) => check (f.slices.all fun (h, l) => l ≤ h && h < wbits) (.fieldOutside p.kind f.name)) ++
    match d.kind? p.kind with
    | none => [.patternNoKind p.kind]
    | some k => check (p.fields.map (fun f => (f.name, f.width)) == k.fields) (.fieldMismatch p.kind)) ++
  dc.illegal.flatMap (fun (e : Enc) => check (e.mask < 2 ^ (e.parcels * dc.parcel) && e.bits &&& e.mask == e.bits)
    (.fixedOutside "an illegal encoding")) ++
  d.sem.kinds.flatMap (fun (k : Kind) => check (pats.any (·.kind == k.name)) (.kindNoPattern k.name)) ++
  (pairs pats).flatMap (fun (p, q) => check (!(p.overlaps q && p.prio == q.prio)) (.overlap p.kind q.kind))

/-- The trap entry's context: the cause's code, the trap's value, the pc. -/
def IsaDesc.entryCtx (d : IsaDesc) : List Ty :=
  [.bv d.control.causeWidth, .bv d.config.regWidth, .bv d.config.addrWidth]

/-- The references of everything a step uses besides the kinds' bodies. -/
def IsaDesc.controlRefs (d : IsaDesc) : List Ref :=
  [.space d.control.fetch, .cause d.control.illegal] ++ d.control.faults.map (.cause ·.2) ++
  (d.control.ret.map (fun e => [Ref.eff e])).getD [] ++ d.control.vector.refs ++
  d.control.entry.flatMap Upd.refs ++
  d.control.hooks.flatMap (fun h => .cause h.cause :: h.cond.refs ++ h.ack.flatMap Upd.refs) ++
  d.platform.regions.map (.space ·.space)

/-- **Every name used is declared**: the faults the theorems of `LIFT/Desc/Compose.lean` rest on. -/
def IsaDesc.undeclaredFaults (d : IsaDesc) : List Fault :=
  d.sem.kinds.flatMap (fun k => d.refFaults k.name k.body.refs) ++
  d.sem.fns.flatMap (fun f => d.refFaults f.name f.body.refs) ++
  d.state.effs.flatMap (fun e => d.refFaults e.name (e.result.refs ++ e.upds.flatMap Upd.refs)) ++
  d.refFaults "the control and platform parts" d.controlRefs

def IsaDesc.typeFaults (d : IsaDesc) : List Fault :=
  let D := d.decls
  d.sem.kinds.flatMap (fun k =>
    let F := k.fields.map fun (n, w) => (n, Ty.bv w)
    ((k.body.refs.filterMap fun | .field n => some n | _ => none).filter (fun n => !(F.any (·.1 == n)))).map
      (fun n => Fault.undeclared (.field n) k.name) ++
    check (k.body.wt D F []) (.illTyped k.name)) ++
  d.sem.fns.flatMap (fun f => check (!f.body.hasCall) (.fnCalls f.name) ++
    check (f.body.hasTy D [] f.args f.res) (.illTyped f.name)) ++
  d.state.effs.flatMap (fun e => check (e.result.hasTy D [] e.args e.res && e.upds.all (·.wt D e.args))
    (.illTyped e.name)) ++
  check (d.control.vector.hasTy D [] d.entryCtx (.bv d.config.addrWidth) && d.control.entry.all (·.wt D d.entryCtx))
    (.illTyped "the trap entry") ++
  d.control.hooks.flatMap (fun h => check (h.cond.hasTy D [] [] .bool && h.ack.all (·.wt D []))
    (.illTyped h.name))

def IsaDesc.platformFaults (d : IsaDesc) : List Fault :=
  (pairs d.platform.regions).flatMap fun (a, b) =>
    check (!(a.space == b.space && a.base < b.base + b.size && b.base < a.base + a.size))
      (.regionOverlap a.name b.name)

def IsaDesc.hintFaults (d : IsaDesc) : List Fault :=
  let h := d.hints
  (h.hot.filter (fun n => !(d.declares (.scalar n) || d.declares (.file n)))).map .hintName ++
  (h.plainRam.filter (fun n => !d.platform.regions.any (·.name == n))).map .hintName ++
  ((h.blockEnds ++ h.invalidates).filter (fun n => !d.sem.kinds.any (·.name == n))).map .hintName

/-- **The faults of a description**, each named. -/
def IsaDesc.faults (d : IsaDesc) : List Fault :=
  d.nameFaults ++ d.widthFaults ++ d.fileFaults ++ d.decodeFaults ++ d.undeclaredFaults ++
  d.typeFaults ++ d.platformFaults ++ d.hintFaults

/-- **A well-formed description**: it has no fault. -/
def IsaDesc.WF (d : IsaDesc) : Prop := d.faults = []

instance (d : IsaDesc) : Decidable d.WF := inferInstanceAs (Decidable (d.faults = []))

/-! ## A module's clashes -/

/-- The names a module declares, with their namespaces (as `IsaDesc.names`). -/
def Module.names (m : Module) : List (String × String) :=
  [("module", m.name)] ++ m.params.map (("param", ·.name)) ++ m.files.map (("state", ·.name)) ++
  m.scalars.map (("state", ·.name)) ++ m.effs.map (("effect", ·.name)) ++ m.kinds.map (("kind", ·.name)) ++
  m.fns.map (("fn", ·.name)) ++ m.causes.map (("cause", ·.name)) ++ m.hooks.map (("hook", ·.name))

/-- Whether the module may write or call a reference: its own state and effects, or the base's
shared ones. -/
def Module.mayWrite (d : IsaDesc) (m : Module) : Ref → Bool
  | .scalar n => m.scalars.any (·.name == n) || d.state.scalars.any (fun s => s.name == n && s.shared)
  | .file n => m.files.any (·.name == n) || d.state.files.any (fun f => f.name == n && f.shared)
  | .eff n => m.effs.any (·.name == n) || d.state.effs.any (fun e => e.name == n && e.shared)
  | _ => true

def Ref.name : Ref → String
  | .param n | .scalar n | .file n | .fn n | .eff n | .space n | .cause n | .field n => n

/-- **The clashes of a module with its base.** -/
def Module.faults (d : IsaDesc) (m : Module) : List Fault :=
  let base := d.names
  (m.names.filter (fun (ns, n) => base.any (fun (ns', n') => ns' == ns && n' == n))).map (.clashName ·.2) ++
  (m.patterns.flatMap fun p => (d.decode.patterns.filter fun q => p.overlaps q && p.prio == q.prio).map
    fun q => .clashEncoding p.kind q.kind) ++
  (m.illegal.flatMap fun e => (d.decode.patterns.filter (e.overlapsP ·)).map
    fun q => .clashEncoding "illegal encoding" q.kind) ++
  (m.kinds.map (fun k => (k.name, k.body.writes)) ++ m.effs.map (fun e => (e.name, e.upds.flatMap Upd.writes)) ++
    m.hooks.map (fun h => (h.name, h.ack.flatMap Upd.writes))).flatMap
    (fun (c, ws) => (ws.filter (!m.mayWrite d ·)).map fun r => .foreignWrite c r.name)

/-- A module is fit for a base: no clash. -/
def Module.OK (d : IsaDesc) (m : Module) : Prop := m.faults d = []

instance (d : IsaDesc) (m : Module) : Decidable (m.OK d) := inferInstanceAs (Decidable (_ = []))

/-- Compose when the module has no clash and the composed description is well-formed; otherwise
the faults. -/
def composeChecked (d : IsaDesc) (m : Module) : Except (List Fault) IsaDesc :=
  let fs := m.faults d ++ (compose d m).faults
  if fs.isEmpty then .ok (compose d m) else .error fs

end LIFT.Desc
