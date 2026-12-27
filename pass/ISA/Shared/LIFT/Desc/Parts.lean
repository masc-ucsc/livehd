/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: an ISA description, its seven parts, and extension modules

An ISA description (`IsaDesc`) is one deep Lean term with seven parts. Every part is first-order
data (names, numbers, ISem+ terms), so a description has a text form (`LIFT/Desc/Text.lean`), a
decidable check (`LIFT/Desc/WF.lean`) and a meaning (`LIFT/Desc/Meaning.lean`).

| part | type | what it declares |
|---|---|---|
| configuration | `Config` | the register and address widths, the modules composed in, named configuration entries |
| state | `State` | register files (width, size, index map, hard-wired entries), named state elements, address spaces, named effects |
| decode | `Decode` | the parcel size, the length rule on the first parcel, patterns (fixed bits, fields as bit slices, a priority, a place for assembly syntax), illegal encodings |
| semantics | `Semantics` | instruction kinds (typed fields and an ISem+ body) and helper functions |
| control | `Control` | the step's hooks: interrupt hooks, the fetch space, trap causes, trap entry to a vector, trap return, the commit rule |
| platform | `Platform` | the memory map (RAM and devices: a program-exit device, a counter whose reads change it) and the reset pc |
| hints | `Hints` | what a fast engine may assume; never part of the meaning |

**Extension modules** (`Module`). A module adds state, effects, decode patterns and illegal
encodings, instruction kinds, helpers, configuration entries, trap causes and interrupt hooks.
`compose d m` appends each of them to the base's lists, so every base declaration is found first.
`Module.faults` (`LIFT/Desc/WF.lean`) refuses a module that clashes with its base. The composed
description is an ordinary description.

**Ownership.** A register file, a named state element and a named effect say whether extension
modules may write or call them (`shared`). A module's instructions may write its own state and the
base's shared state only.

Version 0 leaves out, and later versions add: guards on modes and extensions in the decode part,
assembly syntax (only a place for it, `Pattern.asm`), trap syndromes, loops, a choice oracle,
floating point, packets, address translation, counters and timers, and more devices.
-/
import LIFT.Desc.IR

namespace LIFT.Desc

open LIFT.ISem (Ty)

/-! ## Configuration -/

/-- A named configuration entry: an implementation-defined choice, read by `PExpr.param`. -/
structure Param where
  name  : String
  width : Nat
  value : Nat
  deriving DecidableEq, Repr

structure Config where
  /-- the ISA's name -/
  name      : String
  /-- the width of the general registers and of a trap's value -/
  regWidth  : Nat
  /-- the width of the pc and of addresses -/
  addrWidth : Nat
  /-- the extension modules composed in, in order -/
  exts      : List String
  params    : List Param
  deriving DecidableEq, Repr

/-! ## State -/

/-- Where an index of a register file goes: a storage slot, or a hard-wired value (reads give it,
writes are dropped). -/
inductive RegIx where
  | slot (n : Nat)
  | fixed (v : Nat)
  deriving DecidableEq, Repr

/-- A register file: `2 ^ idxWidth` indices, each mapped to one of `size` slots of `width` bits or
to a hard-wired value. -/
structure RegFile where
  name     : String
  width    : Nat
  idxWidth : Nat
  size     : Nat
  /-- one entry per index, index 0 first -/
  map      : List RegIx
  /-- extension modules may write it -/
  shared   : Bool
  deriving DecidableEq, Repr

/-- A named state element (a flags register, a privilege level, a saved pc). -/
structure Scalar where
  name   : String
  ty     : Ty
  /-- the value at reset (a Boolean: `0` or `1`) -/
  reset  : Nat
  shared : Bool
  deriving DecidableEq, Repr

/-- A byte-addressed address space. -/
structure Space where
  name      : String
  addrWidth : Nat
  deriving DecidableEq, Repr

/-- One update of an effect, a trap entry or an interrupt hook. Every expression of a list of
updates reads the state before the first update. -/
inductive Upd where
  | sreg (name : String) (v : PExpr)
  | reg (file : String) (idx v : PExpr)
  deriving DecidableEq, Repr

/-- A named effect: an atomic change of named state with a result. Its arguments are the bound
values `var 0`, `var 1`, ... in order. -/
structure Eff where
  name   : String
  args   : List Ty
  res    : Ty
  result : PExpr
  upds   : List Upd
  shared : Bool
  deriving DecidableEq, Repr

structure State where
  files   : List RegFile
  scalars : List Scalar
  spaces  : List Space
  effs    : List Eff
  deriving DecidableEq, Repr

/-! ## Decode -/

/-- A field: bit slices `(hi, lo)` of the instruction word, concatenated, the first slice highest. -/
structure Field where
  name   : String
  slices : List (Nat × Nat)
  deriving DecidableEq, Repr

/-- A decode pattern: the words of `parcels` parcels whose bits under `mask` are `bits` are the
kind `kind`, with these fields. Of two matching patterns, the one with the higher `prio` wins. -/
structure Pattern where
  kind    : String
  parcels : Nat
  mask    : Nat
  bits    : Nat
  fields  : List Field
  prio    : Nat
  /-- the assembly syntax (a later version of the format defines it) -/
  asm     : Option String
  deriving DecidableEq, Repr

/-- A set of encodings: the words of `parcels` parcels whose bits under `mask` are `bits`. -/
structure Enc where
  parcels : Nat
  mask    : Nat
  bits    : Nat
  deriving DecidableEq, Repr

/-- A length rule: a first parcel whose bits under `mask` are `bits` starts an instruction of
`parcels` parcels. -/
structure LenRule where
  mask    : Nat
  bits    : Nat
  parcels : Nat
  deriving DecidableEq, Repr

structure Decode where
  /-- the parcel size in bits (a multiple of 8); parcels are little-endian, the first lowest -/
  parcel     : Nat
  /-- the length rules, the first that matches wins -/
  lenRules   : List LenRule
  /-- the length when no rule matches -/
  lenDefault : Nat
  patterns   : List Pattern
  /-- illegal (reserved) encodings: they win over every pattern -/
  illegal    : List Enc
  deriving DecidableEq, Repr

/-! ## Semantics -/

/-- An instruction kind: its fields (name and width) and its body. -/
structure Kind where
  name   : String
  fields : List (String × Nat)
  body   : PStmt String
  deriving DecidableEq, Repr

/-- A helper: a pure function of its arguments (`var 0`, `var 1`, ... in order) and the state. -/
structure Fn where
  name : String
  args : List Ty
  res  : Ty
  body : PExpr
  deriving DecidableEq, Repr

structure Semantics where
  kinds : List Kind
  fns   : List Fn
  deriving DecidableEq, Repr

/-! ## Control -/

/-- How an instruction's results are committed. Version 0 has one rule. -/
inductive Commit where
  /-- one instruction at a time, its effects in order -/
  | sequential
  deriving DecidableEq, Repr

structure Cause where
  name : String
  code : Nat
  deriving DecidableEq, Repr

/-- An interrupt hook: checked before each fetch (the hooks in order); when `cond` holds, its
updates `ack` are made and a trap with `cause` (value 0) is taken at the pc. -/
structure Hook where
  name  : String
  cond  : PExpr
  cause : String
  ack   : List Upd
  deriving DecidableEq, Repr

structure Control where
  /-- the address space instructions are fetched from -/
  fetch      : String
  commit     : Commit
  /-- the width of a cause's code as trap entry sees it -/
  causeWidth : Nat
  causes     : List Cause
  /-- the cause of an illegal instruction (its value is the instruction word) -/
  illegal    : String
  /-- the cause of a failed access, by access type (its value is the address) -/
  faults     : List (Access × String)
  /-- trap entry: the handler's address. Context: `var 0` the cause's code (`causeWidth` bits),
  `var 1` the trap's value (`regWidth` bits), `var 2` the pc the trap is taken at (`addrWidth`). -/
  vector     : PExpr
  /-- trap entry: the updates (same context) -/
  entry      : List Upd
  /-- trap return: the effect instructions call to return from a handler, if there is one -/
  ret        : Option String
  hooks      : List Hook
  deriving DecidableEq, Repr

/-! ## Platform -/

/-- What answers the accesses to a region. -/
inductive Dev where
  /-- memory: every access type -/
  | ram
  /-- the program-exit device: a write ends the program, its value the exit code -/
  | exit
  /-- a counter: a read returns the number of earlier reads (a read that changes the state) -/
  | counter
  deriving DecidableEq, Repr

structure Region where
  name  : String
  space : String
  base  : Nat
  size  : Nat
  dev   : Dev
  deriving DecidableEq, Repr

structure Platform where
  regions : List Region
  resetPc : Nat
  deriving DecidableEq, Repr

/-! ## Hints -/

/-- What a fast engine may assume. Hints never change the meaning; an engine proves each use. -/
structure Hints where
  /-- state elements an engine should keep in machine registers -/
  hot         : List String
  /-- regions known to be plain RAM -/
  plainRam    : List String
  /-- kinds that end a basic block -/
  blockEnds   : List String
  /-- kinds after which a decode cache is invalid -/
  invalidates : List String
  deriving DecidableEq, Repr

/-! ## The description -/

structure IsaDesc where
  config   : Config
  state    : State
  decode   : Decode
  sem      : Semantics
  control  : Control
  platform : Platform
  hints    : Hints
  deriving DecidableEq, Repr

/-! ## Extension modules -/

structure Module where
  name     : String
  params   : List Param
  files    : List RegFile
  scalars  : List Scalar
  effs     : List Eff
  patterns : List Pattern
  illegal  : List Enc
  kinds    : List Kind
  fns      : List Fn
  causes   : List Cause
  hooks    : List Hook
  deriving DecidableEq, Repr

/-- **The composition rule**: the module's declarations after the base's, and its name in the
configuration's list of modules. -/
def compose (d : IsaDesc) (m : Module) : IsaDesc where
  config   := { d.config with exts := d.config.exts ++ [m.name], params := d.config.params ++ m.params }
  state    := { d.state with files := d.state.files ++ m.files, scalars := d.state.scalars ++ m.scalars,
                             effs := d.state.effs ++ m.effs }
  decode   := { d.decode with patterns := d.decode.patterns ++ m.patterns, illegal := d.decode.illegal ++ m.illegal }
  sem      := { kinds := d.sem.kinds ++ m.kinds, fns := d.sem.fns ++ m.fns }
  control  := { d.control with causes := d.control.causes ++ m.causes, hooks := d.control.hooks ++ m.hooks }
  platform := d.platform
  hints    := d.hints

/-! ## Lookups by name (the first declaration wins) -/

def IsaDesc.file? (d : IsaDesc) (n : String) : Option RegFile := d.state.files.find? (·.name == n)
def IsaDesc.scalar? (d : IsaDesc) (n : String) : Option Scalar := d.state.scalars.find? (·.name == n)
def IsaDesc.space? (d : IsaDesc) (n : String) : Option Space := d.state.spaces.find? (·.name == n)
def IsaDesc.eff? (d : IsaDesc) (n : String) : Option Eff := d.state.effs.find? (·.name == n)
def IsaDesc.kind? (d : IsaDesc) (n : String) : Option Kind := d.sem.kinds.find? (·.name == n)
def IsaDesc.fn? (d : IsaDesc) (n : String) : Option Fn := d.sem.fns.find? (·.name == n)
def IsaDesc.param? (d : IsaDesc) (n : String) : Option Param := d.config.params.find? (·.name == n)
def IsaDesc.cause? (d : IsaDesc) (n : String) : Option Cause := d.control.causes.find? (·.name == n)

/-- The sorts of what a description declares (the type check's input). -/
def IsaDesc.decls (d : IsaDesc) : Decls where
  params  := d.config.params.map fun p => (p.name, .bv p.width)
  scalars := d.state.scalars.map fun s => (s.name, s.ty)
  files   := d.state.files.map fun f => (f.name, f.idxWidth, f.width)
  spaces  := d.state.spaces.map fun s => (s.name, s.addrWidth)
  fns     := d.sem.fns.map fun f => (f.name, f.args, f.res)
  effs    := d.state.effs.map fun e => (e.name, e.args, e.res)
  causes  := d.control.causes.map (·.name)
  pcw     := d.config.addrWidth
  tvw     := d.config.regWidth

/-- Whether the description declares a name (in the namespace of the reference). Fields are
checked per kind, not here. -/
def IsaDesc.declares (d : IsaDesc) : Ref → Bool
  | .param n => d.config.params.any (·.name == n)
  | .scalar n => d.state.scalars.any (·.name == n)
  | .file n => d.state.files.any (·.name == n)
  | .fn n => d.sem.fns.any (·.name == n)
  | .eff n => d.state.effs.any (·.name == n)
  | .space n => d.state.spaces.any (·.name == n)
  | .cause n => d.control.causes.any (·.name == n)
  | .field _ => true

/-! ## The names of updates -/

def Upd.refs : Upd → List Ref
  | .sreg n v => .scalar n :: v.refs
  | .reg f i v => .file f :: i.refs ++ v.refs

def Upd.writes : Upd → List Ref
  | .sreg n _ => [.scalar n]
  | .reg f _ _ => [.file f]

end LIFT.Desc
