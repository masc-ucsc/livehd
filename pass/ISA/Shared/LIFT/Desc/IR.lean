/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: ISem+, the semantics IR of an ISA description

`ISem` (`LIFT/ISem.lean`) says what one instruction does over a state with one register file, CSRs
by number and one memory. ISem+ is the IR of an ISA description (`LIFT/Desc/Parts.lean`). It adds:

1. **Named state and named effects.** A term reads and writes state elements by name (`sreg`,
   `wsreg`: a flags register, a privilege level, a reservation) and calls named effects (`eff`: an
   atomic change of named state with a result, such as a trap return). It calls named helper
   functions (`call`) and reads named configuration entries (`param`).
2. **Several register files.** `reg f i` and `wreg f i v` name the file `f`. Each file has its own
   width, size and index map (`LIFT/Desc/Parts.lean`). The pc's width is the address width, which
   need not be a register's width.
3. **Access types, and reads that change the state.** A load or a store names an address space and
   an access type (`Access`: read, write, read-modify-write, fetch). A load returns a new state with
   its value, so a device read may change the state.

**Terms are first-order data.** ISem's terms are typed in Lean (`Expr S Γ t`). An ISem+ term is plain
syntax: a description is data that a text form carries, that `compose` merges and that a decidable
check (`LIFT/Desc/WF.lean`) accepts or refuses with a named fault. The check includes the type check
of this file (`PExpr.ty?`, `PStmt.wt`). The meaning (`PExpr.eval`, `PStmt.exec`) runs on every term;
a value of the wrong sort reads as a default, which a well-typed term never meets.

**Names and variables.** An instruction's fields are read by name (`fld`). Values that a statement
binds (a load's value, a register read of the current state, an effect's result) are variables by
position, the latest first (`var 0`), as in `ISem`.

**Meaning.** `PExpr.eval` and `PStmt.exec` run a term on any state `σ` with an interface
(`PIface`), as `ISem`'s meaning does. Expressions read the state before the instruction (`s0`);
effects change the current state. The reference interface of a description is in
`LIFT/Desc/Meaning.lean`; `LIFT/Desc/Embed.lean` embeds `ISem` into ISem+ with its meaning kept.
-/
import LIFT.ISem

namespace LIFT.Desc

open LIFT.ISem (Ty)

/-! ## Values -/

/-- A value of ISem+: a bit vector of some width, or a Boolean. -/
inductive Val where
  | bv (w : Nat) (x : BitVec w)
  | bool (b : Bool)
  deriving DecidableEq, Repr

instance : Inhabited Val := ⟨.bv 0 0⟩

/-- The value as a bit vector of width `w` (cut or zero-extended; a Boolean is one bit). -/
def Val.asBv (w : Nat) : Val → BitVec w
  | .bv _ x => x.setWidth w
  | .bool b => (BitVec.ofBool b).setWidth w

/-- The value as a Boolean (a bit vector is true when it is not zero). -/
def Val.asBool : Val → Bool
  | .bool b => b
  | .bv _ x => x != 0

/-- The value as a natural number. -/
def Val.toNat : Val → Nat
  | .bv _ x => x.toNat
  | .bool b => b.toNat

/-- The sort of a value. -/
def Val.ty : Val → Ty
  | .bv w _ => .bv w
  | .bool _ => .bool

/-- A Lean value of sort `t` as a value. -/
def Val.of : (t : Ty) → t.denote → Val
  | .bv w, x => .bv w x
  | .bool, b => .bool b

/-! ## Operators -/

/-- The operators on two bit vectors of one width, with a result of that width. -/
inductive BinOp where
  | add | sub | mul | and | or | xor | udiv | urem | sdiv | srem | mulhss | mulhsu | mulhuu
  deriving DecidableEq, Repr

def BinOp.apply {w : Nat} : BinOp → BitVec w → BitVec w → BitVec w
  | .add, a, b => a + b
  | .sub, a, b => a - b
  | .mul, a, b => a * b
  | .and, a, b => a &&& b
  | .or, a, b => a ||| b
  | .xor, a, b => a ^^^ b
  | .udiv, a, b => a / b
  | .urem, a, b => a % b
  | .sdiv, a, b => a.sdiv b
  | .srem, a, b => a.srem b
  | .mulhss, a, b => ISem.mulhss a b
  | .mulhsu, a, b => ISem.mulhsu a b
  | .mulhuu, a, b => ISem.mulhuu a b

/-- The shifts: the amount is the value of a bit vector of any width. -/
inductive ShOp where
  | shl | lshr | ashr
  deriving DecidableEq, Repr

def ShOp.apply {w v : Nat} : ShOp → BitVec w → BitVec v → BitVec w
  | .shl, a, b => a <<< b
  | .lshr, a, b => a >>> b
  | .ashr, a, b => a.sshiftRight b.toNat

/-- The compares of two bit vectors of one width. -/
inductive CmpOp where
  | eq | ult | slt
  deriving DecidableEq, Repr

def CmpOp.apply {w : Nat} : CmpOp → BitVec w → BitVec w → Bool
  | .eq, a, b => a == b
  | .ult, a, b => a.ult b
  | .slt, a, b => a.slt b

/-- The Boolean connectives. -/
inductive LogOp where
  | and | or
  deriving DecidableEq, Repr

def LogOp.apply : LogOp → Bool → Bool → Bool
  | .and, a, b => a && b
  | .or, a, b => a || b

/-- How a memory access uses its location. -/
inductive Access where
  /-- a data read -/
  | read
  /-- a data write -/
  | write
  /-- the read or the write of a read-modify-write (an atomic memory operation) -/
  | rmw
  /-- an instruction fetch -/
  | fetch
  deriving DecidableEq, Repr

/-! ## Terms -/

mutual
/-- An expression. It reads the state before the instruction. -/
inductive PExpr where
  /-- a value bound by an earlier statement, the latest first -/
  | var (i : Nat)
  /-- a field of the instruction, by name -/
  | fld (name : String)
  /-- the constant `v` of width `w` (taken modulo `2^w`) -/
  | lit (w v : Nat)
  | blit (b : Bool)
  /-- a configuration entry, by name -/
  | param (name : String)
  /-- the pc of the instruction -/
  | pc
  /-- the pc of the next instruction in sequence -/
  | npc
  /-- a named state element -/
  | sreg (name : String)
  /-- an entry of the register file `file`, through its index map -/
  | reg (file : String) (idx : PExpr)
  | bin (op : BinOp) (a b : PExpr)
  | sh (op : ShOp) (a b : PExpr)
  | cmp (op : CmpOp) (a b : PExpr)
  | not (a : PExpr)
  | zext (w : Nat) (a : PExpr)
  | sext (w : Nat) (a : PExpr)
  /-- `len` bits from bit `start` -/
  | extract (start len : Nat) (a : PExpr)
  | concat (a b : PExpr)
  | ofBool (a : PExpr)
  | bit (i : Nat) (a : PExpr)
  | log (op : LogOp) (a b : PExpr)
  | bnot (a : PExpr)
  | ite (c a b : PExpr)
  /-- a named function of its arguments and the state (a helper of the description) -/
  | call (name : String) (args : PArgs)
/-- A list of arguments. -/
inductive PArgs where
  | nil
  | cons (a : PExpr) (as : PArgs)
end

deriving instance DecidableEq for PExpr, PArgs
deriving instance Repr for PExpr, PArgs

/-- The arguments as a list. -/
def PArgs.toList : PArgs → List PExpr
  | .nil => []
  | .cons a as => a :: as.toList

/-- A list as arguments. -/
def PArgs.ofList : List PExpr → PArgs
  | [] => .nil
  | a :: as => .cons a (PArgs.ofList as)

/-- An instruction's effects, in order. Each effect names the rest of the instruction, `k`. `C` is
the type of trap causes (a description's are names). -/
inductive PStmt (C : Type) where
  /-- the instruction retires -/
  | ret
  /-- the instruction traps with cause `c` and value `v` -/
  | trap (c : C) (v : PExpr)
  /-- a trap with cause `c` and no value, taken at the pc `a` -/
  | trapAt (c : C) (a : PExpr)
  /-- the instruction is illegal -/
  | illegal
  /-- the hart waits -/
  | wait
  /-- set the pc of the next instruction -/
  | setpc (v : PExpr) (k : PStmt C)
  /-- write the named state element `name` -/
  | wsreg (name : String) (v : PExpr) (k : PStmt C)
  /-- write entry `idx` of the register file `file` -/
  | wreg (file : String) (idx v : PExpr) (k : PStmt C)
  | ite (c : PExpr) (a b : PStmt C)
  /-- read `n` bytes at `a` in the address space `space`, for the access `acc`; the rest sees the
  value as `var 0`. The read may change the state (a device). A fault traps with its cause and the
  address. -/
  | load (space : String) (acc : Access) (n : Nat) (a : PExpr) (k : PStmt C)
  /-- write the `n` bytes of `v` at `a` in `space`, for the access `acc`. A fault traps with its
  cause and the address. -/
  | store (space : String) (acc : Access) (n : Nat) (a v : PExpr) (k : PStmt C)
  /-- read the named state element of the current state; the rest sees it as `var 0` -/
  | rdsreg (name : String) (k : PStmt C)
  /-- read entry `idx` (an expression over the state before the instruction) of the register file
  `file` in the current state; the rest sees it as `var 0` -/
  | rdreg (file : String) (idx : PExpr) (k : PStmt C)
  /-- the named effect `name` on its arguments; it changes the state and the rest sees its result
  as `var 0` -/
  | eff (name : String) (args : PArgs) (k : PStmt C)
  deriving DecidableEq, Repr

/-- How an instruction ends: as `ISem.Outcome`, with values for its bit vectors. -/
inductive POutcome (C : Type) where
  | retire
  | trap (c : C) (v : Val)
  | illegal
  | wait
  | trapAt (c : C) (pc : Val)
  deriving DecidableEq, Repr

/-! ## The interface and the meaning -/

/-- The state an ISem+ term runs on, seen through these operations. -/
structure PIface (C : Type) (σ : Type) where
  /-- the pc of the instruction -/
  pc     : σ → Val
  /-- the pc of the next instruction in sequence -/
  npc    : σ → Val
  /-- set the pc of the next instruction -/
  setPc  : σ → Val → σ
  /-- a configuration entry -/
  param  : String → Val
  /-- a named state element -/
  rdS    : σ → String → Val
  wrS    : σ → String → Val → σ
  /-- entry `i` of a register file -/
  rdR    : σ → String → Val → Val
  wrR    : σ → String → Val → Val → σ
  /-- read `n` bytes in a space for an access: the value or the fault, and the state after -/
  load   : σ → String → Access → Nat → Val → Except C Val × σ
  /-- write `n` bytes in a space for an access: `none` or the fault, and the state after -/
  store  : σ → String → Access → Nat → Val → Val → Option C × σ
  /-- a named function of its arguments and the state -/
  call   : σ → String → List Val → Val
  /-- a named effect: its result and the state after -/
  eff    : σ → String → List Val → Val × σ

/-! ### Operators on values -/

def Val.bin (op : BinOp) : Val → Val → Val
  | .bv w x, b => .bv w (op.apply x (b.asBv w))
  | .bool _, _ => default

def Val.sh (op : ShOp) : Val → Val → Val
  | .bv w x, .bv _ y => .bv w (op.apply x y)
  | _, _ => default

def Val.cmp (op : CmpOp) : Val → Val → Val
  | .bv w x, b => .bool (op.apply x (b.asBv w))
  | .bool _, _ => default

def Val.not : Val → Val
  | .bv w x => .bv w (~~~x)
  | .bool _ => default

def Val.zext (v : Nat) : Val → Val
  | .bv _ x => .bv v (x.setWidth v)
  | .bool _ => default

def Val.sext (v : Nat) : Val → Val
  | .bv _ x => .bv v (x.signExtend v)
  | .bool _ => default

def Val.extract (start len : Nat) : Val → Val
  | .bv _ x => .bv len (x.extractLsb' start len)
  | .bool _ => default

def Val.concat : Val → Val → Val
  | .bv _ x, .bv _ y => .bv _ (x ++ y)
  | _, _ => default

def Val.ofBool : Val → Val
  | .bool b => .bv 1 (BitVec.ofBool b)
  | .bv _ _ => default

def Val.bit (i : Nat) : Val → Val
  | .bv _ x => .bool (x.getLsbD i)
  | .bool _ => default

mutual
/-- The value of an expression: the instruction's fields `F` (by name), the bound values `env`
(latest first), the state `s` before the instruction. -/
def PExpr.eval {C σ : Type} (I : PIface C σ) (F : List (String × Val)) (env : List Val) (s : σ) :
    PExpr → Val
  | .var i => env[i]?.getD default
  | .fld n => (F.lookup n).getD default
  | .lit w v => .bv w (BitVec.ofNat w v)
  | .blit b => .bool b
  | .param n => I.param n
  | .pc => I.pc s
  | .npc => I.npc s
  | .sreg n => I.rdS s n
  | .reg f i => I.rdR s f (PExpr.eval I F env s i)
  | .bin op a b => (PExpr.eval I F env s a).bin op (PExpr.eval I F env s b)
  | .sh op a b => (PExpr.eval I F env s a).sh op (PExpr.eval I F env s b)
  | .cmp op a b => (PExpr.eval I F env s a).cmp op (PExpr.eval I F env s b)
  | .not a => (PExpr.eval I F env s a).not
  | .zext w a => (PExpr.eval I F env s a).zext w
  | .sext w a => (PExpr.eval I F env s a).sext w
  | .extract st l a => (PExpr.eval I F env s a).extract st l
  | .concat a b => (PExpr.eval I F env s a).concat (PExpr.eval I F env s b)
  | .ofBool a => (PExpr.eval I F env s a).ofBool
  | .bit i a => (PExpr.eval I F env s a).bit i
  | .log op a b => .bool (op.apply (PExpr.eval I F env s a).asBool (PExpr.eval I F env s b).asBool)
  | .bnot a => .bool (!(PExpr.eval I F env s a).asBool)
  | .ite c a b => if (PExpr.eval I F env s c).asBool then PExpr.eval I F env s a else PExpr.eval I F env s b
  | .call n as => I.call s n (PArgs.eval I F env s as)
/-- The values of arguments. -/
def PArgs.eval {C σ : Type} (I : PIface C σ) (F : List (String × Val)) (env : List Val) (s : σ) :
    PArgs → List Val
  | .nil => []
  | .cons a as => PExpr.eval I F env s a :: PArgs.eval I F env s as
end

/-- Run a statement: `s0` is the state before the instruction (what expressions read), `s` the
current state (what effects change). Returns the outcome and the final state. -/
def PStmt.exec {C σ : Type} (I : PIface C σ) (s0 : σ) (F : List (String × Val)) :
    List Val → PStmt C → σ → POutcome C × σ
  | _, .ret, s => (.retire, s)
  | env, .trap c v, s => (.trap c (v.eval I F env s0), s)
  | env, .trapAt c a, s => (.trapAt c (a.eval I F env s0), s)
  | _, .illegal, s => (.illegal, s)
  | _, .wait, s => (.wait, s)
  | env, .setpc v k, s => k.exec I s0 F env (I.setPc s (v.eval I F env s0))
  | env, .wsreg n v k, s => k.exec I s0 F env (I.wrS s n (v.eval I F env s0))
  | env, .wreg f i v k, s => k.exec I s0 F env (I.wrR s f (i.eval I F env s0) (v.eval I F env s0))
  | env, .ite c a b, s => if (c.eval I F env s0).asBool then a.exec I s0 F env s else b.exec I s0 F env s
  | env, .load sp acc n a k, s =>
    match I.load s sp acc n (a.eval I F env s0) with
    | (.ok v, s') => k.exec I s0 F (v :: env) s'
    | (.error e, s') => (.trap e (a.eval I F env s0), s')
  | env, .store sp acc n a v k, s =>
    match I.store s sp acc n (a.eval I F env s0) (v.eval I F env s0) with
    | (none, s') => k.exec I s0 F env s'
    | (some e, s') => (.trap e (a.eval I F env s0), s')
  | env, .rdsreg n k, s => k.exec I s0 F (I.rdS s n :: env) s
  | env, .rdreg f i k, s => k.exec I s0 F (I.rdR s f (i.eval I F env s0) :: env) s
  | env, .eff n as k, s =>
    let r := I.eff s n (as.eval I F env s0)
    k.exec I s0 F (r.1 :: env) r.2

/-- One instruction: its term, run from the state `s` with the fields `F`. -/
def PStmt.run {C σ : Type} (I : PIface C σ) (t : PStmt C) (F : List (String × Val)) (s : σ) :
    POutcome C × σ :=
  t.exec I s F [] s

/-! ## The names a term uses -/

/-- A name a term uses, with its namespace. -/
inductive Ref where
  | param (n : String)
  | scalar (n : String)
  | file (n : String)
  | fn (n : String)
  | eff (n : String)
  | space (n : String)
  | cause (n : String)
  | field (n : String)
  deriving DecidableEq, Repr

mutual
/-- The names an expression uses. -/
def PExpr.refs : PExpr → List Ref
  | .var _ | .lit _ _ | .blit _ | .pc | .npc => []
  | .fld n => [.field n]
  | .param n => [.param n]
  | .sreg n => [.scalar n]
  | .reg f i => .file f :: PExpr.refs i
  | .bin _ a b | .sh _ a b | .cmp _ a b | .concat a b | .log _ a b => PExpr.refs a ++ PExpr.refs b
  | .not a | .zext _ a | .sext _ a | .extract _ _ a | .ofBool a | .bit _ a | .bnot a => PExpr.refs a
  | .ite c a b => PExpr.refs c ++ PExpr.refs a ++ PExpr.refs b
  | .call n as => .fn n :: PArgs.refs as
/-- The names arguments use. -/
def PArgs.refs : PArgs → List Ref
  | .nil => []
  | .cons a as => PExpr.refs a ++ PArgs.refs as
end

/-- The names a statement uses (its causes as `Ref.cause`). -/
def PStmt.refs : PStmt String → List Ref
  | .ret | .illegal | .wait => []
  | .trap c v | .trapAt c v => .cause c :: v.refs
  | .setpc v k => v.refs ++ k.refs
  | .wsreg n v k => .scalar n :: v.refs ++ k.refs
  | .wreg f i v k => .file f :: i.refs ++ v.refs ++ k.refs
  | .ite c a b => c.refs ++ a.refs ++ b.refs
  | .load sp _ _ a k => .space sp :: a.refs ++ k.refs
  | .store sp _ _ a v k => .space sp :: a.refs ++ v.refs ++ k.refs
  | .rdsreg n k => .scalar n :: k.refs
  | .rdreg f i k => .file f :: i.refs ++ k.refs
  | .eff n as k => .eff n :: as.refs ++ k.refs

/-- The state a statement writes and the effects it calls: the names its `wsreg`, `wreg` and `eff`
name (what a module may only do to state it owns or the base shares). -/
def PStmt.writes : PStmt String → List Ref
  | .ret | .illegal | .wait | .trap _ _ | .trapAt _ _ => []
  | .setpc _ k | .load _ _ _ _ k | .store _ _ _ _ _ k | .rdsreg _ k | .rdreg _ _ k => k.writes
  | .wsreg n _ k => .scalar n :: k.writes
  | .wreg f _ _ k => .file f :: k.writes
  | .ite _ a b => a.writes ++ b.writes
  | .eff n _ k => .eff n :: k.writes

mutual
/-- Whether an expression calls a helper. -/
def PExpr.hasCall : PExpr → Bool
  | .var _ | .lit _ _ | .blit _ | .pc | .npc | .fld _ | .param _ | .sreg _ => false
  | .reg _ i => PExpr.hasCall i
  | .bin _ a b | .sh _ a b | .cmp _ a b | .concat a b | .log _ a b => PExpr.hasCall a || PExpr.hasCall b
  | .not a | .zext _ a | .sext _ a | .extract _ _ a | .ofBool a | .bit _ a | .bnot a => PExpr.hasCall a
  | .ite c a b => PExpr.hasCall c || PExpr.hasCall a || PExpr.hasCall b
  | .call _ _ => true
def PArgs.hasCall : PArgs → Bool
  | .nil => false
  | .cons a as => PExpr.hasCall a || PArgs.hasCall as
end

/-! ## The type check -/

/-- The sorts of what a description declares, for the type check. -/
structure Decls where
  params  : List (String × Ty)
  scalars : List (String × Ty)
  /-- name, index width, entry width -/
  files   : List (String × Nat × Nat)
  /-- name, address width -/
  spaces  : List (String × Nat)
  /-- name, argument sorts, result sort -/
  fns     : List (String × List Ty × Ty)
  effs    : List (String × List Ty × Ty)
  causes  : List String
  /-- the pc's width (the address width) -/
  pcw     : Nat
  /-- a trap value's width -/
  tvw     : Nat

mutual
/-- The sort of an expression, or `none` if it is ill-typed: the fields' sorts `F`, the bound
values' sorts `Γ`. -/
def PExpr.ty? (D : Decls) (F : List (String × Ty)) (Γ : List Ty) : PExpr → Option Ty
  | .var i => Γ[i]?
  | .fld n => F.lookup n
  | .lit w v => if v < 2 ^ w then some (.bv w) else none
  | .blit _ => some .bool
  | .param n => D.params.lookup n
  | .pc | .npc => some (.bv D.pcw)
  | .sreg n => D.scalars.lookup n
  | .reg f i =>
    match D.files.lookup f, PExpr.ty? D F Γ i with
    | some (iw, w), some (.bv iw') => if iw' = iw then some (.bv w) else none
    | _, _ => none
  | .bin _ a b =>
    match PExpr.ty? D F Γ a, PExpr.ty? D F Γ b with
    | some (.bv w), some (.bv w') => if w = w' then some (.bv w) else none
    | _, _ => none
  | .sh _ a b =>
    match PExpr.ty? D F Γ a, PExpr.ty? D F Γ b with
    | some (.bv w), some (.bv _) => some (.bv w)
    | _, _ => none
  | .cmp _ a b =>
    match PExpr.ty? D F Γ a, PExpr.ty? D F Γ b with
    | some (.bv w), some (.bv w') => if w = w' then some .bool else none
    | _, _ => none
  | .not a =>
    match PExpr.ty? D F Γ a with
    | some (.bv w) => some (.bv w)
    | _ => none
  | .zext v a | .sext v a =>
    match PExpr.ty? D F Γ a with
    | some (.bv _) => some (.bv v)
    | _ => none
  | .extract _ len a =>
    match PExpr.ty? D F Γ a with
    | some (.bv _) => some (.bv len)
    | _ => none
  | .concat a b =>
    match PExpr.ty? D F Γ a, PExpr.ty? D F Γ b with
    | some (.bv w), some (.bv v) => some (.bv (w + v))
    | _, _ => none
  | .ofBool a =>
    match PExpr.ty? D F Γ a with
    | some .bool => some (.bv 1)
    | _ => none
  | .bit _ a =>
    match PExpr.ty? D F Γ a with
    | some (.bv _) => some .bool
    | _ => none
  | .log _ a b =>
    match PExpr.ty? D F Γ a, PExpr.ty? D F Γ b with
    | some .bool, some .bool => some .bool
    | _, _ => none
  | .bnot a =>
    match PExpr.ty? D F Γ a with
    | some .bool => some .bool
    | _ => none
  | .ite c a b =>
    match PExpr.ty? D F Γ c, PExpr.ty? D F Γ a, PExpr.ty? D F Γ b with
    | some .bool, some t, some u => if t = u then some t else none
    | _, _, _ => none
  | .call n as =>
    match D.fns.lookup n, PArgs.tys? D F Γ as with
    | some (ts, r), some ts' => if ts' = ts then some r else none
    | _, _ => none
/-- The sorts of arguments. -/
def PArgs.tys? (D : Decls) (F : List (String × Ty)) (Γ : List Ty) : PArgs → Option (List Ty)
  | .nil => some []
  | .cons a as =>
    match PExpr.ty? D F Γ a, PArgs.tys? D F Γ as with
    | some t, some ts => some (t :: ts)
    | _, _ => none
end

/-- Whether an expression has sort `t`. -/
def PExpr.hasTy (D : Decls) (F : List (String × Ty)) (Γ : List Ty) (e : PExpr) (t : Ty) : Bool :=
  e.ty? D F Γ == some t

/-- Whether a statement is well-typed: every expression has the sort its place needs, a load
reads (`read`, `rmw` or `fetch`) at an address of its space's width, a store writes (`write` or
`rmw`), and every cause is declared. -/
def PStmt.wt (D : Decls) (F : List (String × Ty)) : List Ty → PStmt String → Bool
  | _, .ret | _, .illegal | _, .wait => true
  | Γ, .trap c v => D.causes.contains c && v.hasTy D F Γ (.bv D.tvw)
  | Γ, .trapAt c a => D.causes.contains c && a.hasTy D F Γ (.bv D.pcw)
  | Γ, .setpc v k => v.hasTy D F Γ (.bv D.pcw) && k.wt D F Γ
  | Γ, .wsreg n v k =>
    (match D.scalars.lookup n with
     | some t => v.hasTy D F Γ t
     | none => false) && k.wt D F Γ
  | Γ, .wreg f i v k =>
    (match D.files.lookup f with
     | some (iw, w) => i.hasTy D F Γ (.bv iw) && v.hasTy D F Γ (.bv w)
     | none => false) && k.wt D F Γ
  | Γ, .ite c a b => c.hasTy D F Γ .bool && a.wt D F Γ && b.wt D F Γ
  | Γ, .load sp acc n a k =>
    (match D.spaces.lookup sp with
     | some aw => a.hasTy D F Γ (.bv aw)
     | none => false) && acc != .write && k.wt D F (.bv (8 * n) :: Γ)
  | Γ, .store sp acc n a v k =>
    (match D.spaces.lookup sp with
     | some aw => a.hasTy D F Γ (.bv aw)
     | none => false) && (acc == .write || acc == .rmw) && v.hasTy D F Γ (.bv (8 * n)) &&
      k.wt D F Γ
  | Γ, .rdsreg n k =>
    match D.scalars.lookup n with
    | some t => k.wt D F (t :: Γ)
    | none => false
  | Γ, .rdreg f i k =>
    match D.files.lookup f with
    | some (iw, w) => i.hasTy D F Γ (.bv iw) && k.wt D F (.bv w :: Γ)
    | none => false
  | Γ, .eff n as k =>
    match D.effs.lookup n, as.tys? D F Γ with
    | some (ts, r), some ts' => ts' == ts && k.wt D F (r :: Γ)
    | _, _ => false

end LIFT.Desc
