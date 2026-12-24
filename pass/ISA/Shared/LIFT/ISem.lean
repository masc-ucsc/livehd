/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: `ISem`, the instruction-semantics IR, for every ISA

An `ISem` term says what one instruction does. It has two layers.

- **Expressions** (`Expr S Γ t`): values of sort `t`, a bit vector of any width or a Boolean. They
  read the state before the instruction (the pc, the fall-through pc, registers, CSRs), the
  instruction's fields and the values of earlier loads (the variables of the context `Γ`), and
  constants. The operators are those RV32I and M need: add, sub, and, or, xor, not, the shifts,
  signed and unsigned compares, extract, zero and sign extension, concatenation, `ite`, the product
  and its high halves, division and remainder.
- **Statements** (`Stmt S C Γ`): the effects, in order. Write a register, set the next pc, write a
  CSR, read or write memory, branch on a Boolean, retire, or trap with a cause and a value. A
  statement is a tree: each effect names the rest of the instruction (`k`), and a branch has two
  rests. A load binds its value as a new variable of the context.
- **The system part** (milestone M4, CSR and system instructions): the privilege (`Expr.priv`), the
  CSR access check (`Expr.csrOK`), a CSR read and write at a computed number (`Stmt.rdcsr`, which binds
  the value like a load, and `Stmt.wrcsr`), the return from a trap handler (`Stmt.xret`, which binds the
  pc to resume at), and three more ways to end: the instruction is illegal, the hart waits, or a trap
  with a cause and no value is taken at a pc (`illegal`, `wait`, `trapAt`).

**Meaning.** `Expr.eval` and `Stmt.exec` run a term on an abstract state `σ`, given a small
interface (`Iface`): the pc, the fall-through pc and its update, register read and write, memory
read and write of `n` bytes (each may fault), CSR read and write, the privilege, the CSR access check
and the return from a trap handler. Expressions read the state as it was before the instruction
(`s0`); effects change the current state. A load and a CSR read (`rdcsr`) read the current state.

**Why this shape.** An ISA's reference model (RISC-V: `LIFTRV32Sail.RV32_Arch_Model`) is one instance of the
interface. A fast simulator is another. A compiler from `ISem` to fast code then needs one theorem
for all terms, not one per instruction (`pass/ISA/Generator/README.md`).

**Tables.** `Inst` is a term with its fields' values. `Entry` is one row of an ISA's table of
instruction kinds, with the proof that the model's step is the row's term. The reifier
(`ISemReify.lean`) makes the terms, the rows and the proofs from the model.

**Room to grow (not used yet).** More sorts (`Ty`: integers, arrays), bounded loops, and channels
(transaction-level specs). Each is a new constructor and a new case of `eval` or `exec`, as the system
part was: its constructors come after the old ones, which keep their meaning.

Route 2's expression language (`LIFTRVIla.IExpr`) is a fragment of `Expr`: its embedding and its
theorem are in `LIFTRVIla/ISem.lean`.
-/

namespace LIFT.ISem

/-! ## Sorts, contexts, environments -/

/-- The sorts of `ISem` values. -/
inductive Ty where
  | bv (w : Nat)
  | bool
  deriving DecidableEq, Repr

/-- The Lean type of a sort's values. -/
@[reducible] def Ty.denote : Ty → Type
  | .bv w => BitVec w
  | .bool => Bool

/-- A variable of sort `t` in the context `Γ`: its position, counted from the front. -/
inductive Var : List Ty → Ty → Type where
  | here {Γ : List Ty} {t : Ty} : Var (t :: Γ) t
  | there {Γ : List Ty} {t u : Ty} : Var Γ t → Var (u :: Γ) t
  deriving Repr

/-- The values of a context's variables. -/
inductive Env : List Ty → Type where
  | nil : Env []
  | cons {t : Ty} {Γ : List Ty} : t.denote → Env Γ → Env (t :: Γ)

/-- The value of a variable. -/
def Env.get : {Γ : List Ty} → {t : Ty} → Env Γ → Var Γ t → t.denote
  | _, _, .cons v _, .here => v
  | _, _, .cons _ e, .there x => e.get x

@[simp] theorem Env.get_cons_here {t : Ty} {Γ : List Ty} (v : t.denote) (e : Env Γ) :
    (Env.cons v e).get .here = v := rfl

@[simp] theorem Env.get_cons_there {t u : Ty} {Γ : List Ty} (v : u.denote) (e : Env Γ) (x : Var Γ t) :
    (Env.cons v e).get (.there x) = e.get x := rfl

/-! ## The ISA's parameters and the state interface -/

/-- An ISA's widths: registers, the pc and addresses (`xlen`), register numbers (`rw`), CSR
numbers (`cw`). -/
structure Sig where
  xlen : Nat
  rw   : Nat
  cw   : Nat

/-- The state an `ISem` term runs on, seen through these operations. `C` is the ISA's type of
trap causes; a memory access that faults returns one. -/
structure Iface (S : Sig) (C : Type) (σ : Type) where
  /-- the pc of the instruction -/
  pc    : σ → BitVec S.xlen
  /-- the pc of the next instruction in sequence -/
  npc   : σ → BitVec S.xlen
  /-- set the pc of the next instruction -/
  setPc : σ → BitVec S.xlen → σ
  rdReg : σ → BitVec S.rw → BitVec S.xlen
  wrReg : σ → BitVec S.rw → BitVec S.xlen → σ
  /-- read `n` bytes at a (virtual) address, or fault -/
  rdMem : σ → (n : Nat) → BitVec S.xlen → Except C (BitVec (8 * n))
  /-- write `n` bytes at a (virtual) address: `none` and the new state, or the fault and the state -/
  wrMem : σ → (n : Nat) → BitVec S.xlen → BitVec (8 * n) → Option C × σ
  rdCsr : σ → BitVec S.cw → BitVec S.xlen
  wrCsr : σ → BitVec S.cw → BitVec S.xlen → σ
  /-- the current privilege level, as a number (RISC-V: User 0, Supervisor 1, Machine 3) -/
  priv  : σ → BitVec S.xlen
  /-- whether CSR `c` may be accessed at the state's privilege (and written, when the flag is set) -/
  csrOK : σ → BitVec S.cw → Bool → Bool
  /-- return from the trap handler (RISC-V: MRET's part of `exception_handler`): the pc to resume at,
  and the state after -/
  xret  : σ → BitVec S.xlen × σ

/-! ## Operators that core's `BitVec` does not name -/

/-- The high half of the product of two signed values. -/
def mulhss {w : Nat} (a b : BitVec w) : BitVec w := (BitVec.ofInt (2 * w) (a.toInt * b.toInt)).extractLsb' w w

/-- The high half of the product of a signed and an unsigned value. -/
def mulhsu {w : Nat} (a b : BitVec w) : BitVec w :=
  (BitVec.ofInt (2 * w) (a.toInt * (b.toNat : Int))).extractLsb' w w

/-- The high half of the product of two unsigned values. -/
def mulhuu {w : Nat} (a b : BitVec w) : BitVec w :=
  (BitVec.ofInt (2 * w) ((a.toNat : Int) * (b.toNat : Int))).extractLsb' w w

/-! ## Expressions -/

/-- An expression of sort `t` over the context `Γ`, for an ISA with widths `S`. -/
inductive Expr (S : Sig) (Γ : List Ty) : Ty → Type where
  /-- a field of the instruction, or the value of an earlier load -/
  | var {t : Ty} (v : Var Γ t) : Expr S Γ t
  | const {w : Nat} (c : BitVec w) : Expr S Γ (.bv w)
  | bconst (b : Bool) : Expr S Γ .bool
  -- the state before the instruction
  | pc : Expr S Γ (.bv S.xlen)
  | npc : Expr S Γ (.bv S.xlen)
  | reg (r : Expr S Γ (.bv S.rw)) : Expr S Γ (.bv S.xlen)
  | csr (c : BitVec S.cw) : Expr S Γ (.bv S.xlen)
  -- bit vectors of one width
  | add {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | sub {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | mul {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | and {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | or {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | xor {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | not {w : Nat} (a : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | udiv {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | urem {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | sdiv {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | srem {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | mulhss {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | mulhsu {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  | mulhuu {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ (.bv w)
  -- shifts: the amount is the value of `b`, of any width
  | shl {w v : Nat} (a : Expr S Γ (.bv w)) (b : Expr S Γ (.bv v)) : Expr S Γ (.bv w)
  | lshr {w v : Nat} (a : Expr S Γ (.bv w)) (b : Expr S Γ (.bv v)) : Expr S Γ (.bv w)
  | ashr {w v : Nat} (a : Expr S Γ (.bv w)) (b : Expr S Γ (.bv v)) : Expr S Γ (.bv w)
  -- widths
  | zext {w : Nat} (v : Nat) (a : Expr S Γ (.bv w)) : Expr S Γ (.bv v)
  | sext {w : Nat} (v : Nat) (a : Expr S Γ (.bv w)) : Expr S Γ (.bv v)
  /-- `len` bits from bit `start` (core's `extractLsb'`) -/
  | extract {w : Nat} (start len : Nat) (a : Expr S Γ (.bv w)) : Expr S Γ (.bv len)
  | concat {w v : Nat} (a : Expr S Γ (.bv w)) (b : Expr S Γ (.bv v)) : Expr S Γ (.bv (w + v))
  | ofBool (b : Expr S Γ .bool) : Expr S Γ (.bv 1)
  -- Booleans
  | eq {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ .bool
  | ult {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ .bool
  | slt {w : Nat} (a b : Expr S Γ (.bv w)) : Expr S Γ .bool
  | bit {w : Nat} (i : Nat) (a : Expr S Γ (.bv w)) : Expr S Γ .bool
  | band (a b : Expr S Γ .bool) : Expr S Γ .bool
  | bor (a b : Expr S Γ .bool) : Expr S Γ .bool
  | bnot (a : Expr S Γ .bool) : Expr S Γ .bool
  | ite {t : Ty} (c : Expr S Γ .bool) (a b : Expr S Γ t) : Expr S Γ t
  -- the system part (milestone M4)
  /-- the privilege before the instruction -/
  | priv : Expr S Γ (.bv S.xlen)
  /-- the CSR access check: may CSR `c` be accessed (written, if `w`) at the privilege before the
  instruction -/
  | csrOK (c : Expr S Γ (.bv S.cw)) (w : Expr S Γ .bool) : Expr S Γ .bool

/-- The value of an expression: the context's values `env`, the state `s` before the instruction. -/
def Expr.eval {S : Sig} {C σ : Type} (I : Iface S C σ) {Γ : List Ty} (env : Env Γ) (s : σ) :
    {t : Ty} → Expr S Γ t → t.denote
  | _, .var v => env.get v
  | _, .const c => c
  | _, .bconst b => b
  | _, .pc => I.pc s
  | _, .npc => I.npc s
  | _, .reg r => I.rdReg s (r.eval I env s)
  | _, .csr c => I.rdCsr s c
  | _, .add a b => (a.eval I env s : BitVec _) + b.eval I env s
  | _, .sub a b => (a.eval I env s : BitVec _) - b.eval I env s
  | _, .mul a b => (a.eval I env s : BitVec _) * b.eval I env s
  | _, .and a b => (a.eval I env s : BitVec _) &&& b.eval I env s
  | _, .or a b => (a.eval I env s : BitVec _) ||| b.eval I env s
  | _, .xor a b => (a.eval I env s : BitVec _) ^^^ b.eval I env s
  | _, .not a => ~~~(a.eval I env s : BitVec _)
  | _, .udiv a b => (a.eval I env s : BitVec _) / b.eval I env s
  | _, .urem a b => (a.eval I env s : BitVec _) % b.eval I env s
  | _, .sdiv a b => (a.eval I env s : BitVec _).sdiv (b.eval I env s)
  | _, .srem a b => (a.eval I env s : BitVec _).srem (b.eval I env s)
  | _, .mulhss a b => ISem.mulhss (a.eval I env s : BitVec _) (b.eval I env s)
  | _, .mulhsu a b => ISem.mulhsu (a.eval I env s : BitVec _) (b.eval I env s)
  | _, .mulhuu a b => ISem.mulhuu (a.eval I env s : BitVec _) (b.eval I env s)
  | _, .shl a b => (a.eval I env s : BitVec _) <<< (b.eval I env s : BitVec _)
  | _, .lshr a b => (a.eval I env s : BitVec _) >>> (b.eval I env s : BitVec _)
  | _, .ashr a b => (a.eval I env s : BitVec _).sshiftRight (b.eval I env s : BitVec _).toNat
  | _, .zext v a => (a.eval I env s : BitVec _).setWidth v
  | _, .sext v a => (a.eval I env s : BitVec _).signExtend v
  | _, .extract start len a => (a.eval I env s : BitVec _).extractLsb' start len
  | _, .concat a b => (a.eval I env s : BitVec _) ++ (b.eval I env s : BitVec _)
  | _, .ofBool b => BitVec.ofBool (b.eval I env s)
  | _, .eq a b => (a.eval I env s : BitVec _) == b.eval I env s
  | _, .ult a b => (a.eval I env s : BitVec _).ult (b.eval I env s)
  | _, .slt a b => (a.eval I env s : BitVec _).slt (b.eval I env s)
  | _, .bit i a => (a.eval I env s : BitVec _).getLsbD i
  | _, .band a b => (a.eval I env s : Bool) && b.eval I env s
  | _, .bor a b => (a.eval I env s : Bool) || b.eval I env s
  | _, .bnot a => !(a.eval I env s : Bool)
  | _, .ite c a b => if (c.eval I env s : Bool) then a.eval I env s else b.eval I env s
  | _, .priv => I.priv s
  | _, .csrOK c w => I.csrOK s (c.eval I env s) (w.eval I env s)

/-! ## Statements -/

/-- How an instruction ends: it retires, or it traps with a cause and a value (an address, or
whatever the ISA records). The system part adds: the instruction is illegal (the ISA traps with its
encoding), the hart waits (for an interrupt), or a trap with a cause and no value is taken at a pc
(RISC-V: ECALL, Sail's `Trap` result). -/
inductive Outcome (C : Type) (w : Nat) where
  | retire
  | trap (c : C) (v : BitVec w)
  | illegal
  | wait
  | trapAt (c : C) (pc : BitVec w)
  deriving Repr, DecidableEq

/-- An instruction's effects. Each effect names the rest of the instruction, `k`. -/
inductive Stmt (S : Sig) (C : Type) : List Ty → Type where
  /-- the instruction retires -/
  | ret {Γ : List Ty} : Stmt S C Γ
  /-- the instruction traps with cause `c` and value `v` -/
  | trap {Γ : List Ty} (c : C) (v : Expr S Γ (.bv S.xlen)) : Stmt S C Γ
  /-- write register `r` -/
  | wreg {Γ : List Ty} (r : Expr S Γ (.bv S.rw)) (v : Expr S Γ (.bv S.xlen)) (k : Stmt S C Γ) : Stmt S C Γ
  /-- set the pc of the next instruction -/
  | setpc {Γ : List Ty} (v : Expr S Γ (.bv S.xlen)) (k : Stmt S C Γ) : Stmt S C Γ
  /-- write CSR `c` (an extension point; RV32I and M do not use it) -/
  | wcsr {Γ : List Ty} (c : BitVec S.cw) (v : Expr S Γ (.bv S.xlen)) (k : Stmt S C Γ) : Stmt S C Γ
  /-- branch -/
  | ite {Γ : List Ty} (c : Expr S Γ .bool) (a b : Stmt S C Γ) : Stmt S C Γ
  /-- read `n` bytes at `a`; the rest sees the value as the variable `.here`. A fault traps with
  the fault and the address. -/
  | load {Γ : List Ty} (n : Nat) (a : Expr S Γ (.bv S.xlen)) (k : Stmt S C (.bv (8 * n) :: Γ)) : Stmt S C Γ
  /-- write the `n` bytes of `v` at `a`. A fault traps with the fault and the address. -/
  | store {Γ : List Ty} (n : Nat) (a : Expr S Γ (.bv S.xlen)) (v : Expr S Γ (.bv (8 * n))) (k : Stmt S C Γ) :
      Stmt S C Γ
  -- the system part (milestone M4)
  /-- read CSR `c` (a number computed by an expression) of the current state; the rest sees the value
  as the variable `.here`. A run reaches it only after the access check (`Stmt.AccessOK`). -/
  | rdcsr {Γ : List Ty} (c : Expr S Γ (.bv S.cw)) (k : Stmt S C (.bv S.xlen :: Γ)) : Stmt S C Γ
  /-- write CSR `c` (a computed number); `wcsr` is the same with a literal number -/
  | wrcsr {Γ : List Ty} (c : Expr S Γ (.bv S.cw)) (v : Expr S Γ (.bv S.xlen)) (k : Stmt S C Γ) : Stmt S C Γ
  /-- return from the trap handler (`Iface.xret`); the rest sees the pc to resume at as `.here` -/
  | xret {Γ : List Ty} (k : Stmt S C (.bv S.xlen :: Γ)) : Stmt S C Γ
  /-- the instruction is illegal -/
  | illegal {Γ : List Ty} : Stmt S C Γ
  /-- the hart waits -/
  | wait {Γ : List Ty} : Stmt S C Γ
  /-- a trap with cause `c` and no value, taken at the pc `a` -/
  | trapAt {Γ : List Ty} (c : C) (a : Expr S Γ (.bv S.xlen)) : Stmt S C Γ

/-- Run a statement: `s0` is the state before the instruction (what expressions read), `s` the
current state (what effects change). Returns the outcome and the final state. -/
def Stmt.exec {S : Sig} {C σ : Type} (I : Iface S C σ) (s0 : σ) :
    {Γ : List Ty} → Env Γ → Stmt S C Γ → σ → Outcome C S.xlen × σ
  | _, _, .ret, s => (.retire, s)
  | _, env, .trap c v, s => (.trap c (v.eval I env s0), s)
  | _, env, .wreg r v k, s => k.exec I s0 env (I.wrReg s (r.eval I env s0) (v.eval I env s0))
  | _, env, .setpc v k, s => k.exec I s0 env (I.setPc s (v.eval I env s0))
  | _, env, .wcsr c v k, s => k.exec I s0 env (I.wrCsr s c (v.eval I env s0))
  | _, env, .ite c a b, s => if (c.eval I env s0 : Bool) then a.exec I s0 env s else b.exec I s0 env s
  | _, env, .load n a k, s =>
    match I.rdMem s n (a.eval I env s0) with
    | .ok v => k.exec I s0 (.cons v env) s
    | .error e => (.trap e (a.eval I env s0), s)
  | _, env, .store n a v k, s =>
    match I.wrMem s n (a.eval I env s0) (v.eval I env s0) with
    | (none, s') => k.exec I s0 env s'
    | (some e, s') => (.trap e (a.eval I env s0), s')
  | _, env, .rdcsr c k, s => k.exec I s0 (.cons (I.rdCsr s (c.eval I env s0)) env) s
  | _, env, .wrcsr c v k, s => k.exec I s0 env (I.wrCsr s (c.eval I env s0) (v.eval I env s0))
  | _, env, .xret k, s => k.exec I s0 (.cons (I.xret s).1 env) (I.xret s).2
  | _, _, .illegal, s => (.illegal, s)
  | _, _, .wait, s => (.wait, s)
  | _, env, .trapAt c x, s => (.trapAt c (x.eval I env s0), s)

/-- One instruction: its term, run from the state `s` with the fields `env`. -/
def Stmt.run {S : Sig} {C σ : Type} (I : Iface S C σ) {Γ : List Ty} (t : Stmt S C Γ) (env : Env Γ) (s : σ) :
    Outcome C S.xlen × σ :=
  t.exec I s env s

/-- A statement's size: the number of its statement and expression nodes. For reports. -/
def Expr.size {S : Sig} {Γ : List Ty} : {t : Ty} → Expr S Γ t → Nat
  | _, .var _ | _, .const _ | _, .bconst _ | _, .pc | _, .npc | _, .csr _ => 1
  | _, .reg r | _, .not r | _, .zext _ r | _, .sext _ r | _, .extract _ _ r | _, .ofBool r | _, .bit _ r
  | _, .bnot r => r.size + 1
  | _, .add a b | _, .sub a b | _, .mul a b | _, .and a b | _, .or a b | _, .xor a b | _, .udiv a b
  | _, .urem a b | _, .sdiv a b | _, .srem a b | _, .mulhss a b | _, .mulhsu a b | _, .mulhuu a b
  | _, .shl a b | _, .lshr a b | _, .ashr a b | _, .concat a b | _, .eq a b | _, .ult a b | _, .slt a b
  | _, .band a b | _, .bor a b => a.size + b.size + 1
  | _, .ite c a b => c.size + a.size + b.size + 1
  | _, .priv => 1
  | _, .csrOK c w => c.size + w.size + 1

/-- A statement's size: the number of its statement and expression nodes. -/
def Stmt.size {S : Sig} {C : Type} : {Γ : List Ty} → Stmt S C Γ → Nat
  | _, .ret => 1
  | _, .trap _ v => v.size + 1
  | _, .wreg r v k => r.size + v.size + k.size + 1
  | _, .setpc v k | _, .wcsr _ v k => v.size + k.size + 1
  | _, .ite c a b => c.size + a.size + b.size + 1
  | _, .load _ a k => a.size + k.size + 1
  | _, .store _ a v k => a.size + v.size + k.size + 1
  | _, .rdcsr c k => c.size + k.size + 1
  | _, .wrcsr c v k => c.size + v.size + k.size + 1
  | _, .xret k => k.size + 1
  | _, .illegal | _, .wait => 1
  | _, .trapAt _ x => x.size + 1

/-! ## Tables of instructions -/

/-- The context of a statement (its fields' sorts). -/
@[reducible] def Stmt.ctx {S : Sig} {C : Type} {Γ : List Ty} (_ : Stmt S C Γ) : List Ty := Γ

/-- One instruction's term with the values of its fields: what an ISA's decoder hands to `ISem`. -/
structure Inst (S : Sig) (C : Type) where
  Γ   : List Ty
  t   : Stmt S C Γ
  env : Env Γ

/-- One row of an ISA's table: an instruction kind's name, its term, how its fields make the
model's instruction (`instr`), and the proof that the model's step `f` on that instruction is the
term run by `run` (`sound`). Tables are made by `isem_table` (`ISemReify.lean`). -/
structure Entry {S : Sig} {C I σ R : Type} (f : σ → I → R)
    (run : {Γ : List Ty} → Stmt S C Γ → Env Γ → σ → R) where
  name  : String
  Γ     : List Ty
  t     : Stmt S C Γ
  instr : Env Γ → I
  sound : ∀ (env : Env Γ) (s : σ), f s (instr env) = run t env s

/-! ## Facts every instance uses -/

/-- A run is `exec` from the state itself. -/
theorem Stmt.run_eq {S : Sig} {C σ : Type} (I : Iface S C σ) {Γ : List Ty} (t : Stmt S C Γ) (env : Env Γ) (s : σ) :
    t.run I env s = t.exec I s env s := rfl

/-- A statement made only of branches, register and CSR writes, CSR reads, pc updates, trap returns
and `ret` never traps (it retires). -/
def Stmt.noTrap {S : Sig} {C : Type} : {Γ : List Ty} → Stmt S C Γ → Bool
  | _, .ret => true
  | _, .trap _ _ => false
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k => k.noTrap
  | _, .ite _ a b => a.noTrap && b.noTrap
  | _, .load _ _ _ | _, .store _ _ _ _ => false
  | _, .rdcsr _ k | _, .wrcsr _ _ k | _, .xret k => k.noTrap
  | _, .illegal | _, .wait | _, .trapAt _ _ => false

theorem Stmt.exec_noTrap {S : Sig} {C σ : Type} (I : Iface S C σ) (s0 : σ) :
    {Γ : List Ty} → (env : Env Γ) → (t : Stmt S C Γ) → t.noTrap = true → (s : σ) →
      (t.exec I s0 env s).1 = .retire
  | _, _, .ret, _, _ => rfl
  | _, _, .trap _ _, h, _ => by simp [noTrap] at h
  | _, env, .wreg _ _ k, h, s => Stmt.exec_noTrap I s0 env k h _
  | _, env, .setpc _ k, h, s => Stmt.exec_noTrap I s0 env k h _
  | _, env, .wcsr _ _ k, h, s => Stmt.exec_noTrap I s0 env k h _
  | _, env, .ite c a b, h, s => by
    simp only [noTrap, Bool.and_eq_true] at h
    simp only [exec]
    split
    · exact Stmt.exec_noTrap I s0 env a h.1 s
    · exact Stmt.exec_noTrap I s0 env b h.2 s
  | _, _, .load _ _ _, h, _ => by simp [noTrap] at h
  | _, _, .store _ _ _ _, h, _ => by simp [noTrap] at h
  | _, env, .rdcsr c k, h, s => Stmt.exec_noTrap I s0 _ k h _
  | _, env, .wrcsr _ _ k, h, s => Stmt.exec_noTrap I s0 env k h _
  | _, env, .xret k, h, s => Stmt.exec_noTrap I s0 _ k h _
  | _, _, .illegal, h, _ => by simp [noTrap] at h
  | _, _, .wait, h, _ => by simp [noTrap] at h
  | _, _, .trapAt _ _, h, _ => by simp [noTrap] at h

end LIFT.ISem
