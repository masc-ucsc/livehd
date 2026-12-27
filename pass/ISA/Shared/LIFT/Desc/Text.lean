/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the text form of ISA descriptions and modules (S-expressions)

The text form carries a description (`IsaDesc.render`, `IsaDesc.parse`) or an extension module
(`Module.render`, `Module.parse`) as an S-expression, for tools written outside Lean (importers).
The format: `pass/ISA/formats/isa_desc.md`.

**The text has no meaning of its own.** Lean parses it into the deep terms, and only the terms have
a meaning (`LIFT/Desc/Meaning.lean`). A parser bug can only give a wrong description, which the
round trip and the tests catch; it cannot change what a description means.

**The round trip.** `parse? (render d) = some d` is decided in the kernel on the fixtures
(`LIFT/Desc/Fixture/Toy.lean`), on characters: `parse?_render` turns it into the round trip of the
characters (`String.toList_ofList`), which the kernel evaluates without converting the long text to
a `String` and back. Every function here is structurally recursive (the reader's depth is bounded by
fuel, the number of tokens), so the kernel evaluates it. Atoms are lists of characters, and keywords
are compared as lists of characters.

Lexical rules: `(` and `)`; atoms (names, keywords and numbers) between blanks; numbers in decimal
or with `0x`; strings in double quotes, with `\"` and `\\`; `;` starts a comment to the end of the
line.
-/
import LIFT.Desc.Parts

namespace LIFT.Desc

open LIFT.ISem (Ty)

/-! ## S-expressions -/

inductive SX where
  | atom (cs : List Char)
  | str (cs : List Char)
  | list (xs : List SX)
  deriving Inhabited

/-- A string's characters with `"` and `\` escaped. -/
def escape : List Char → List Char
  | [] => []
  | c :: cs => if c == '"' || c == '\\' then '\\' :: c :: escape cs else c :: escape cs

mutual
/-- An S-expression on one line. -/
def SX.flat : SX → List Char
  | .atom cs => cs
  | .str cs => '"' :: escape cs ++ ['"']
  | .list xs => '(' :: SX.flatL xs ++ [')']
def SX.flatL : List SX → List Char
  | [] => []
  | [x] => SX.flat x
  | x :: xs => SX.flat x ++ ' ' :: SX.flatL xs
end

/-- A list with its children on lines of their own, indented by `ind` blanks. -/
def SX.block (ind : Nat) (head : List Char) (kids : List (List Char)) : List Char :=
  '(' :: head ++ (kids.flatMap fun k => '\n' :: List.replicate ind ' ' ++ k) ++ [')']

mutual
/-- The length of an S-expression on one line (`(SX.flat x).length`), counted without writing it. -/
def SX.width : SX → Nat
  | .atom cs => cs.length
  | .str cs => (escape cs).length + 2
  | .list xs => SX.widthL xs + 2
def SX.widthL : List SX → Nat
  | [] => 0
  | [x] => SX.width x
  | x :: xs => SX.width x + 1 + SX.widthL xs
end

mutual
/-- An S-expression laid out: a list that fits in 120 columns on one line, a longer one with each
child after its first atom on a line of its own. -/
def SX.pretty (ind : Nat) : SX → List Char
  | .list (.atom h :: xs) =>
    if SX.width (.list (.atom h :: xs)) + ind ≤ 120 then SX.flat (.list (.atom h :: xs))
    else SX.block (ind + 2) h (SX.prettyL (ind + 2) xs)
  | x => SX.flat x
def SX.prettyL (ind : Nat) : List SX → List (List Char)
  | [] => []
  | x :: xs => SX.pretty ind x :: SX.prettyL ind xs
end

/-! ## Lexing and reading -/

inductive Tok where
  | lp | rp
  | atom (cs : List Char)
  | str (cs : List Char)

inductive LexMode where
  | normal | comment
  | str (esc : Bool)

def isBlank (c : Char) : Bool := c == ' ' || c == '\n' || c == '\t' || c == '\r'

/-- The atom read so far (reversed), if any, onto the tokens (reversed). -/
def flushAtom (cur : List Char) (acc : List Tok) : List Tok :=
  if cur.isEmpty then acc else .atom cur.reverse :: acc

/-- The tokens of a text: the input, the mode, the atom or string so far (reversed), the tokens so
far (reversed). -/
def lex : List Char → LexMode → List Char → List Tok → Except String (List Tok)
  | [], .normal, cur, acc => .ok (flushAtom cur acc).reverse
  | [], .comment, _, acc => .ok acc.reverse
  | [], .str _, _, _ => .error "a string is not closed"
  | c :: cs, .normal, cur, acc =>
    if c == '(' then lex cs .normal [] (.lp :: flushAtom cur acc)
    else if c == ')' then lex cs .normal [] (.rp :: flushAtom cur acc)
    else if isBlank c then lex cs .normal [] (flushAtom cur acc)
    else if c == ';' then lex cs .comment [] (flushAtom cur acc)
    else if c == '"' then lex cs (.str false) [] (flushAtom cur acc)
    else lex cs .normal (c :: cur) acc
  | c :: cs, .comment, _, acc => if c == '\n' then lex cs .normal [] acc else lex cs .comment [] acc
  | c :: cs, .str esc, cur, acc =>
    if esc then lex cs (.str false) (c :: cur) acc
    else if c == '\\' then lex cs (.str true) cur acc
    else if c == '"' then lex cs .normal [] (.str cur.reverse :: acc)
    else lex cs (.str false) (c :: cur) acc

mutual
/-- One S-expression from the tokens, and the rest. -/
def sxOne : Nat → List Tok → Except String (SX × List Tok)
  | 0, _ => .error "the text is nested too deeply"
  | _, [] => .error "the text ends early"
  | f + 1, .lp :: ts => do
    let (xs, rest) ← sxMany f ts
    pure (.list xs, rest)
  | _, .rp :: _ => .error "an unmatched `)`"
  | _, .atom cs :: ts => .ok (.atom cs, ts)
  | _, .str cs :: ts => .ok (.str cs, ts)
/-- S-expressions up to the closing `)`. -/
def sxMany : Nat → List Tok → Except String (List SX × List Tok)
  | 0, _ => .error "the text is nested too deeply"
  | _, [] => .error "a `(` is never closed"
  | _, .rp :: ts => .ok ([], ts)
  | f + 1, ts => do
    let (x, r1) ← sxOne f ts
    let (xs, r2) ← sxMany f r1
    pure (x :: xs, r2)
end

/-- The one S-expression of a text's characters, and the fuel for reading it (its number of tokens). -/
def SX.readChars (cs : List Char) : Except String (SX × Nat) := do
  let ts ← lex cs .normal [] []
  let (x, rest) ← sxOne (ts.length + 1) ts
  unless rest.isEmpty do throw "text after the end"
  pure (x, ts.length + 1)

/-! ## Basic values -/

abbrev P := Except String

def SX.show (x : SX) : String := String.ofList ((SX.flat x).take 120)

/-- A keyword. -/
def kw (s : String) : SX := .atom s.toList
def tag (t : String) (xs : List SX) : SX := .list (kw t :: xs)
def sname (n : String) : SX := .atom n.toList
def snat (n : Nat) : SX := .atom (Nat.toDigits 10 n)
/-- A number in hexadecimal (masks, fixed bits, addresses). -/
def shex (n : Nat) : SX := .atom ('0' :: 'x' :: Nat.toDigits 16 n)
def sbool (b : Bool) : SX := kw (if b then "true" else "false")

def digitVal (c : Char) : Option Nat :=
  if '0' ≤ c && c ≤ '9' then some (c.toNat - '0'.toNat)
  else if 'a' ≤ c && c ≤ 'f' then some (c.toNat - 'a'.toNat + 10)
  else if 'A' ≤ c && c ≤ 'F' then some (c.toNat - 'A'.toNat + 10)
  else none

/-- The value of digits in base `b`, from the value so far. -/
def digitsVal (b : Nat) : Nat → List Char → Option Nat
  | n, [] => some n
  | n, c :: cs =>
    match digitVal c with
    | some d => if d < b then digitsVal b (n * b + d) cs else none
    | none => none

def natOfChars : List Char → Option Nat
  | '0' :: 'x' :: d :: ds => digitsVal 16 0 (d :: ds)
  | d :: ds => digitsVal 10 0 (d :: ds)
  | [] => none

def pNat : SX → P Nat
  | .atom cs => match natOfChars cs with
    | some n => .ok n
    | none => .error s!"`{String.ofList cs}` is not a number"
  | x => .error s!"not a number: {x.show}"

def pName : SX → P String
  | .atom cs => .ok (String.ofList cs)
  | x => .error s!"not a name: {x.show}"

def pBool : SX → P Bool
  | .atom cs => if cs == "true".toList then .ok true else if cs == "false".toList then .ok false
    else .error s!"`{String.ofList cs}` is not a Boolean"
  | x => .error s!"not a Boolean: {x.show}"

/-- The elements of `(t x ...)`. -/
def pTag (t : String) : SX → P (List SX)
  | .list (.atom h :: xs) => if h == t.toList then .ok xs else .error s!"expected ({t} ...), got ({String.ofList h} ...)"
  | x => .error s!"expected ({t} ...), got {x.show}"

/-- The one element of `(t x)`. -/
def pKv (t : String) (x : SX) : P SX := do
  match ← pTag t x with
  | [y] => pure y
  | _ => throw s!"expected ({t} x): {x.show}"

def pList {α : Type} (f : SX → P α) : List SX → P (List α)
  | [] => .ok []
  | x :: xs => do pure ((← f x) :: (← pList f xs))

/-- `(t x ...)` read element by element. -/
def pTagList {α : Type} (t : String) (f : SX → P α) (x : SX) : P (List α) := do pList f (← pTag t x)

/-- The head keyword and the elements of a list. -/
def pHead : SX → P (List Char × List SX)
  | .list (.atom h :: xs) => .ok (h, xs)
  | x => .error s!"expected a keyword's list, got {x.show}"

def bad {α : Type} (what : String) (x : SX) : P α := .error s!"not {what}: {x.show}"

/-! ## Sorts, operators, access types -/

def _root_.LIFT.ISem.Ty.toSX : Ty → SX
  | .bv w => tag "bv" [snat w]
  | .bool => kw "bool"

def pTy (x : SX) : P Ty :=
  match x with
  | .atom cs => if cs == "bool".toList then .ok .bool else bad "a sort" x
  | _ => do
    match ← pTag "bv" x with
    | [w] => pure (.bv (← pNat w))
    | _ => bad "a sort" x

def BinOp.name : BinOp → String
  | .add => "add" | .sub => "sub" | .mul => "mul" | .and => "and" | .or => "or" | .xor => "xor"
  | .udiv => "udiv" | .urem => "urem" | .sdiv => "sdiv" | .srem => "srem"
  | .mulhss => "mulhss" | .mulhsu => "mulhsu" | .mulhuu => "mulhuu"

def BinOp.all : List BinOp :=
  [.add, .sub, .mul, .and, .or, .xor, .udiv, .urem, .sdiv, .srem, .mulhss, .mulhsu, .mulhuu]

def ShOp.name : ShOp → String | .shl => "shl" | .lshr => "lshr" | .ashr => "ashr"
def ShOp.all : List ShOp := [.shl, .lshr, .ashr]
def CmpOp.name : CmpOp → String | .eq => "eq" | .ult => "ult" | .slt => "slt"
def CmpOp.all : List CmpOp := [.eq, .ult, .slt]
def LogOp.name : LogOp → String | .and => "and" | .or => "or"
def LogOp.all : List LogOp := [.and, .or]
def Access.name : Access → String | .read => "read" | .write => "write" | .rmw => "rmw" | .fetch => "fetch"
def Access.all : List Access := [.read, .write, .rmw, .fetch]
def Dev.name : Dev → String | .ram => "ram" | .exit => "exit" | .counter => "counter"
def Dev.all : List Dev := [.ram, .exit, .counter]

/-- The member of `all` called by the atom. -/
def pEnum {α : Type} (what : String) (all : List α) (name : α → String) : SX → P α
  | .atom cs => match all.find? (fun a => (name a).toList == cs) with
    | some a => .ok a
    | none => .error s!"`{String.ofList cs}` is not {what}"
  | x => bad what x

/-! ## Terms -/

mutual
def PExpr.toSX : PExpr → SX
  | .var i => tag "var" [snat i]
  | .fld n => tag "fld" [sname n]
  | .lit w v => tag "lit" [snat w, snat v]
  | .blit b => tag "blit" [sbool b]
  | .param n => tag "param" [sname n]
  | .pc => kw "pc"
  | .npc => kw "npc"
  | .sreg n => tag "sreg" [sname n]
  | .reg f i => tag "reg" [sname f, PExpr.toSX i]
  | .bin op a b => tag "bin" [kw op.name, PExpr.toSX a, PExpr.toSX b]
  | .sh op a b => tag "sh" [kw op.name, PExpr.toSX a, PExpr.toSX b]
  | .cmp op a b => tag "cmp" [kw op.name, PExpr.toSX a, PExpr.toSX b]
  | .not a => tag "not" [PExpr.toSX a]
  | .zext w a => tag "zext" [snat w, PExpr.toSX a]
  | .sext w a => tag "sext" [snat w, PExpr.toSX a]
  | .extract s l a => tag "extract" [snat s, snat l, PExpr.toSX a]
  | .concat a b => tag "concat" [PExpr.toSX a, PExpr.toSX b]
  | .ofBool a => tag "ofBool" [PExpr.toSX a]
  | .bit i a => tag "bit" [snat i, PExpr.toSX a]
  | .log op a b => tag "log" [kw op.name, PExpr.toSX a, PExpr.toSX b]
  | .bnot a => tag "bnot" [PExpr.toSX a]
  | .ite c a b => tag "ite" [PExpr.toSX c, PExpr.toSX a, PExpr.toSX b]
  | .call n as => tag "call" (sname n :: PArgs.toSXs as)
def PArgs.toSXs : PArgs → List SX
  | .nil => []
  | .cons a as => PExpr.toSX a :: PArgs.toSXs as
end

mutual
/-- An expression from its S-expression (`f`: the depth left). -/
def PExpr.ofSX : Nat → SX → P PExpr
  | 0, _ => .error "an expression is nested too deeply"
  | _ + 1, x@(.atom cs) =>
    if cs == "pc".toList then .ok .pc else if cs == "npc".toList then .ok .npc else bad "an expression" x
  | f + 1, x@(.list (.atom h :: xs)) =>
    match xs with
    | [a] =>
      if h == "var".toList then do pure (.var (← pNat a))
      else if h == "fld".toList then do pure (.fld (← pName a))
      else if h == "blit".toList then do pure (.blit (← pBool a))
      else if h == "param".toList then do pure (.param (← pName a))
      else if h == "sreg".toList then do pure (.sreg (← pName a))
      else if h == "not".toList then do pure (.not (← PExpr.ofSX f a))
      else if h == "ofBool".toList then do pure (.ofBool (← PExpr.ofSX f a))
      else if h == "bnot".toList then do pure (.bnot (← PExpr.ofSX f a))
      else if h == "call".toList then do pure (.call (← pName a) .nil)
      else bad "an expression" x
    | [a, b] =>
      if h == "lit".toList then do pure (.lit (← pNat a) (← pNat b))
      else if h == "reg".toList then do pure (.reg (← pName a) (← PExpr.ofSX f b))
      else if h == "zext".toList then do pure (.zext (← pNat a) (← PExpr.ofSX f b))
      else if h == "sext".toList then do pure (.sext (← pNat a) (← PExpr.ofSX f b))
      else if h == "concat".toList then do pure (.concat (← PExpr.ofSX f a) (← PExpr.ofSX f b))
      else if h == "bit".toList then do pure (.bit (← pNat a) (← PExpr.ofSX f b))
      else if h == "call".toList then do pure (.call (← pName a) (← PArgs.ofSXs f [b]))
      else bad "an expression" x
    | [a, b, c] =>
      if h == "bin".toList then
        do pure (.bin (← pEnum "an operator" BinOp.all BinOp.name a) (← PExpr.ofSX f b) (← PExpr.ofSX f c))
      else if h == "sh".toList then
        do pure (.sh (← pEnum "a shift" ShOp.all ShOp.name a) (← PExpr.ofSX f b) (← PExpr.ofSX f c))
      else if h == "cmp".toList then
        do pure (.cmp (← pEnum "a compare" CmpOp.all CmpOp.name a) (← PExpr.ofSX f b) (← PExpr.ofSX f c))
      else if h == "log".toList then
        do pure (.log (← pEnum "a connective" LogOp.all LogOp.name a) (← PExpr.ofSX f b) (← PExpr.ofSX f c))
      else if h == "extract".toList then do pure (.extract (← pNat a) (← pNat b) (← PExpr.ofSX f c))
      else if h == "ite".toList then do pure (.ite (← PExpr.ofSX f a) (← PExpr.ofSX f b) (← PExpr.ofSX f c))
      else if h == "call".toList then do pure (.call (← pName a) (← PArgs.ofSXs f [b, c]))
      else bad "an expression" x
    | a :: as =>
      if h == "call".toList then do pure (.call (← pName a) (← PArgs.ofSXs f as)) else bad "an expression" x
    | [] => bad "an expression" x
  | _ + 1, x => bad "an expression" x
def PArgs.ofSXs : Nat → List SX → P PArgs
  | 0, _ => .error "an expression is nested too deeply"
  | _ + 1, [] => .ok .nil
  | f + 1, a :: as => do pure (.cons (← PExpr.ofSX f a) (← PArgs.ofSXs f as))
end

def PStmt.toSX : PStmt String → SX
  | .ret => kw "ret"
  | .illegal => kw "illegal"
  | .wait => kw "wait"
  | .trap c v => tag "trap" [sname c, v.toSX]
  | .trapAt c a => tag "trapAt" [sname c, a.toSX]
  | .setpc v k => tag "setpc" [v.toSX, k.toSX]
  | .wsreg n v k => tag "wsreg" [sname n, v.toSX, k.toSX]
  | .wreg f i v k => tag "wreg" [sname f, i.toSX, v.toSX, k.toSX]
  | .ite c a b => tag "ite" [c.toSX, a.toSX, b.toSX]
  | .load sp acc n a k => tag "load" [sname sp, kw acc.name, snat n, a.toSX, k.toSX]
  | .store sp acc n a v k => tag "store" [sname sp, kw acc.name, snat n, a.toSX, v.toSX, k.toSX]
  | .rdsreg n k => tag "rdsreg" [sname n, k.toSX]
  | .rdreg f i k => tag "rdreg" [sname f, i.toSX, k.toSX]
  | .eff n as k => tag "eff" [sname n, .list as.toSXs, k.toSX]

def pAcc : SX → P Access := pEnum "an access type" Access.all Access.name

/-- A statement from its S-expression (`f`: the depth left). -/
def PStmt.ofSX : Nat → SX → P (PStmt String)
  | 0, _ => .error "a statement is nested too deeply"
  | _ + 1, x@(.atom cs) =>
    if cs == "ret".toList then .ok .ret else if cs == "illegal".toList then .ok .illegal
    else if cs == "wait".toList then .ok .wait else bad "a statement" x
  | f + 1, x@(.list (.atom h :: xs)) =>
    match xs with
    | [a, b] =>
      if h == "trap".toList then do pure (.trap (← pName a) (← PExpr.ofSX f b))
      else if h == "trapAt".toList then do pure (.trapAt (← pName a) (← PExpr.ofSX f b))
      else if h == "setpc".toList then do pure (.setpc (← PExpr.ofSX f a) (← PStmt.ofSX f b))
      else if h == "rdsreg".toList then do pure (.rdsreg (← pName a) (← PStmt.ofSX f b))
      else bad "a statement" x
    | [a, b, c] =>
      if h == "wsreg".toList then do pure (.wsreg (← pName a) (← PExpr.ofSX f b) (← PStmt.ofSX f c))
      else if h == "ite".toList then do pure (.ite (← PExpr.ofSX f a) (← PStmt.ofSX f b) (← PStmt.ofSX f c))
      else if h == "rdreg".toList then do pure (.rdreg (← pName a) (← PExpr.ofSX f b) (← PStmt.ofSX f c))
      else if h == "eff".toList then
        match b with
        | .list as => do pure (.eff (← pName a) (← PArgs.ofSXs f as) (← PStmt.ofSX f c))
        | _ => bad "a statement" x
      else bad "a statement" x
    | [a, b, c, d] =>
      if h == "wreg".toList then
        do pure (.wreg (← pName a) (← PExpr.ofSX f b) (← PExpr.ofSX f c) (← PStmt.ofSX f d))
      else bad "a statement" x
    | [a, b, c, d, e] =>
      if h == "load".toList then
        do pure (.load (← pName a) (← pAcc b) (← pNat c) (← PExpr.ofSX f d) (← PStmt.ofSX f e))
      else bad "a statement" x
    | [a, b, c, d, e, g] =>
      if h == "store".toList then
        do pure (.store (← pName a) (← pAcc b) (← pNat c) (← PExpr.ofSX f d) (← PExpr.ofSX f e) (← PStmt.ofSX f g))
      else bad "a statement" x
    | _ => bad "a statement" x
  | _ + 1, x => bad "a statement" x

def Upd.toSX : Upd → SX
  | .sreg n v => tag "sreg" [sname n, v.toSX]
  | .reg f i v => tag "reg" [sname f, i.toSX, v.toSX]

def pUpd (f : Nat) (x : SX) : P Upd := do
  match ← pHead x with
  | (h, [n, v]) => if h == "sreg".toList then pure (.sreg (← pName n) (← PExpr.ofSX f v)) else bad "an update" x
  | (h, [n, i, v]) =>
    if h == "reg".toList then pure (.reg (← pName n) (← PExpr.ofSX f i) (← PExpr.ofSX f v)) else bad "an update" x
  | _ => bad "an update" x

/-! ## The parts -/

def Param.toSX (p : Param) : SX := tag "param" [sname p.name, snat p.width, snat p.value]
def pParam (x : SX) : P Param := do
  match ← pTag "param" x with
  | [n, w, v] => pure { name := ← pName n, width := ← pNat w, value := ← pNat v }
  | _ => bad "a configuration entry" x

def Config.toSX (c : Config) : SX :=
  tag "config" [tag "name" [sname c.name], tag "reg-width" [snat c.regWidth], tag "addr-width" [snat c.addrWidth],
    tag "exts" (c.exts.map sname), tag "params" (c.params.map Param.toSX)]
def pConfig (x : SX) : P Config := do
  match ← pTag "config" x with
  | [n, rw, aw, ex, ps] =>
    pure { name := ← pName (← pKv "name" n), regWidth := ← pNat (← pKv "reg-width" rw),
           addrWidth := ← pNat (← pKv "addr-width" aw), exts := ← pTagList "exts" pName ex,
           params := ← pTagList "params" pParam ps }
  | _ => bad "a configuration" x

def RegIx.toSX : RegIx → SX
  | .slot n => tag "slot" [snat n]
  | .fixed v => tag "fixed" [snat v]
def pRegIx (x : SX) : P RegIx := do
  match ← pHead x with
  | (h, [n]) =>
    if h == "slot".toList then pure (.slot (← pNat n))
    else if h == "fixed".toList then pure (.fixed (← pNat n)) else bad "an index map entry" x
  | _ => bad "an index map entry" x

def RegFile.toSX (r : RegFile) : SX :=
  tag "file" [sname r.name, tag "width" [snat r.width], tag "index-width" [snat r.idxWidth], tag "size" [snat r.size],
    tag "shared" [sbool r.shared], tag "map" (r.map.map RegIx.toSX)]
def pRegFile (x : SX) : P RegFile := do
  match ← pTag "file" x with
  | [n, w, iw, sz, sh, mp] =>
    pure { name := ← pName n, width := ← pNat (← pKv "width" w), idxWidth := ← pNat (← pKv "index-width" iw),
           size := ← pNat (← pKv "size" sz), shared := ← pBool (← pKv "shared" sh), map := ← pTagList "map" pRegIx mp }
  | _ => bad "a register file" x

def Scalar.toSX (s : Scalar) : SX :=
  tag "scalar" [sname s.name, s.ty.toSX, tag "reset" [snat s.reset], tag "shared" [sbool s.shared]]
def pScalar (x : SX) : P Scalar := do
  match ← pTag "scalar" x with
  | [n, t, r, sh] =>
    pure { name := ← pName n, ty := ← pTy t, reset := ← pNat (← pKv "reset" r), shared := ← pBool (← pKv "shared" sh) }
  | _ => bad "a state element" x

def Space.toSX (s : Space) : SX := tag "space" [sname s.name, snat s.addrWidth]
def pSpace (x : SX) : P Space := do
  match ← pTag "space" x with
  | [n, w] => pure { name := ← pName n, addrWidth := ← pNat w }
  | _ => bad "an address space" x

def Eff.toSX (e : Eff) : SX :=
  tag "effect" [sname e.name, tag "args" (e.args.map Ty.toSX), tag "res" [e.res.toSX], tag "result" [e.result.toSX],
    tag "upds" (e.upds.map Upd.toSX), tag "shared" [sbool e.shared]]
def pEff (f : Nat) (x : SX) : P Eff := do
  match ← pTag "effect" x with
  | [n, as, r, v, us, sh] =>
    pure { name := ← pName n, args := ← pTagList "args" pTy as, res := ← pTy (← pKv "res" r),
           result := ← PExpr.ofSX f (← pKv "result" v), upds := ← pTagList "upds" (pUpd f) us,
           shared := ← pBool (← pKv "shared" sh) }
  | _ => bad "an effect" x

def State.toSX (s : State) : SX :=
  tag "state" [tag "files" (s.files.map RegFile.toSX), tag "scalars" (s.scalars.map Scalar.toSX),
    tag "spaces" (s.spaces.map Space.toSX), tag "effects" (s.effs.map Eff.toSX)]
def pState (f : Nat) (x : SX) : P State := do
  match ← pTag "state" x with
  | [fs, ss, sps, es] =>
    pure { files := ← pTagList "files" pRegFile fs, scalars := ← pTagList "scalars" pScalar ss,
           spaces := ← pTagList "spaces" pSpace sps, effs := ← pTagList "effects" (pEff f) es }
  | _ => bad "a state part" x

def Field.toSX (fl : Field) : SX := tag "field" (sname fl.name :: fl.slices.map fun (h, l) => .list [snat h, snat l])
def pSlice : SX → P (Nat × Nat)
  | .list [h, l] => do pure (← pNat h, ← pNat l)
  | x => bad "a bit slice" x
def pField (x : SX) : P Field := do
  match ← pTag "field" x with
  | n :: ss => pure { name := ← pName n, slices := ← pList pSlice ss }
  | _ => bad "a field" x

def Pattern.toSX (p : Pattern) : SX :=
  tag "pattern" [sname p.kind, tag "parcels" [snat p.parcels], tag "mask" [shex p.mask], tag "bits" [shex p.bits],
    tag "prio" [snat p.prio], tag "fields" (p.fields.map Field.toSX),
    tag "asm" (match p.asm with | some a => [.str a.toList] | none => [])]
def pAsm (x : SX) : P (Option String) := do
  match ← pTag "asm" x with
  | [] => pure none
  | [.str a] => pure (some (String.ofList a))
  | _ => bad "an assembly syntax" x
def pPattern (x : SX) : P Pattern := do
  match ← pTag "pattern" x with
  | [k, n, m, b, pr, fs, a] =>
    pure { kind := ← pName k, parcels := ← pNat (← pKv "parcels" n), mask := ← pNat (← pKv "mask" m),
           bits := ← pNat (← pKv "bits" b), prio := ← pNat (← pKv "prio" pr), fields := ← pTagList "fields" pField fs,
           asm := ← pAsm a }
  | _ => bad "a pattern" x

def Enc.toSX (e : Enc) : SX := tag "enc" [snat e.parcels, shex e.mask, shex e.bits]
def pEnc (x : SX) : P Enc := do
  match ← pTag "enc" x with
  | [n, m, b] => pure { parcels := ← pNat n, mask := ← pNat m, bits := ← pNat b }
  | _ => bad "an encoding" x

def LenRule.toSX (r : LenRule) : SX := tag "rule" [shex r.mask, shex r.bits, snat r.parcels]
def pLenRule (x : SX) : P LenRule := do
  match ← pTag "rule" x with
  | [m, b, n] => pure { mask := ← pNat m, bits := ← pNat b, parcels := ← pNat n }
  | _ => bad "a length rule" x

def Decode.toSX (d : Decode) : SX :=
  tag "decode" [tag "parcel" [snat d.parcel], tag "length" (d.lenRules.map LenRule.toSX),
    tag "length-default" [snat d.lenDefault], tag "patterns" (d.patterns.map Pattern.toSX),
    tag "illegal" (d.illegal.map Enc.toSX)]
def pDecode (x : SX) : P Decode := do
  match ← pTag "decode" x with
  | [p, rs, dl, ps, il] =>
    pure { parcel := ← pNat (← pKv "parcel" p), lenRules := ← pTagList "length" pLenRule rs,
           lenDefault := ← pNat (← pKv "length-default" dl), patterns := ← pTagList "patterns" pPattern ps,
           illegal := ← pTagList "illegal" pEnc il }
  | _ => bad "a decode part" x

def Kind.toSX (k : Kind) : SX :=
  tag "kind" [sname k.name, tag "fields" (k.fields.map fun (n, w) => .list [sname n, snat w]), tag "body" [k.body.toSX]]
def pKField : SX → P (String × Nat)
  | .list [n, w] => do pure (← pName n, ← pNat w)
  | x => bad "a field" x
def pKind (f : Nat) (x : SX) : P Kind := do
  match ← pTag "kind" x with
  | [n, fs, b] =>
    pure { name := ← pName n, fields := ← pTagList "fields" pKField fs, body := ← PStmt.ofSX f (← pKv "body" b) }
  | _ => bad "an instruction kind" x

def Fn.toSX (fn : Fn) : SX :=
  tag "fn" [sname fn.name, tag "args" (fn.args.map Ty.toSX), tag "res" [fn.res.toSX], tag "body" [fn.body.toSX]]
def pFn (f : Nat) (x : SX) : P Fn := do
  match ← pTag "fn" x with
  | [n, as, r, b] =>
    pure { name := ← pName n, args := ← pTagList "args" pTy as, res := ← pTy (← pKv "res" r),
           body := ← PExpr.ofSX f (← pKv "body" b) }
  | _ => bad "a helper" x

def Semantics.toSX (s : Semantics) : SX :=
  tag "semantics" [tag "kinds" (s.kinds.map Kind.toSX), tag "fns" (s.fns.map Fn.toSX)]
def pSemantics (f : Nat) (x : SX) : P Semantics := do
  match ← pTag "semantics" x with
  | [ks, fs] => pure { kinds := ← pTagList "kinds" (pKind f) ks, fns := ← pTagList "fns" (pFn f) fs }
  | _ => bad "a semantics part" x

def Cause.toSX (c : Cause) : SX := tag "cause" [sname c.name, snat c.code]
def pCause (x : SX) : P Cause := do
  match ← pTag "cause" x with
  | [n, c] => pure { name := ← pName n, code := ← pNat c }
  | _ => bad "a cause" x

def Hook.toSX (h : Hook) : SX :=
  tag "hook" [sname h.name, tag "cond" [h.cond.toSX], tag "cause" [sname h.cause], tag "ack" (h.ack.map Upd.toSX)]
def pHook (f : Nat) (x : SX) : P Hook := do
  match ← pTag "hook" x with
  | [n, c, ca, a] =>
    pure { name := ← pName n, cond := ← PExpr.ofSX f (← pKv "cond" c), cause := ← pName (← pKv "cause" ca),
           ack := ← pTagList "ack" (pUpd f) a }
  | _ => bad "an interrupt hook" x

def pFault : SX → P (Access × String)
  | .list [a, c] => do pure (← pAcc a, ← pName c)
  | x => bad "a fault cause" x

def Control.toSX (c : Control) : SX :=
  tag "control" [tag "fetch" [sname c.fetch], tag "commit" [kw "sequential"], tag "cause-width" [snat c.causeWidth],
    tag "causes" (c.causes.map Cause.toSX), tag "illegal" [sname c.illegal],
    tag "faults" (c.faults.map fun (a, n) => .list [kw a.name, sname n]), tag "vector" [c.vector.toSX],
    tag "entry" (c.entry.map Upd.toSX), tag "ret" (match c.ret with | some e => [sname e] | none => []),
    tag "hooks" (c.hooks.map Hook.toSX)]
def pRet (x : SX) : P (Option String) := do
  match ← pTag "ret" x with
  | [] => pure none
  | [e] => pure (some (← pName e))
  | _ => bad "a trap return" x
def pControl (f : Nat) (x : SX) : P Control := do
  match ← pTag "control" x with
  | [fe, cm, cw, cs, il, fs, v, en, r, hs] =>
    let _ ← pEnum "a commit rule" [Commit.sequential] (fun _ => "sequential") (← pKv "commit" cm)
    pure { fetch := ← pName (← pKv "fetch" fe), commit := .sequential, causeWidth := ← pNat (← pKv "cause-width" cw),
           causes := ← pTagList "causes" pCause cs, illegal := ← pName (← pKv "illegal" il),
           faults := ← pTagList "faults" pFault fs, vector := ← PExpr.ofSX f (← pKv "vector" v),
           entry := ← pTagList "entry" (pUpd f) en, ret := ← pRet r, hooks := ← pTagList "hooks" (pHook f) hs }
  | _ => bad "a control part" x

def Region.toSX (r : Region) : SX :=
  tag "region" [sname r.name, sname r.space, shex r.base, shex r.size, kw r.dev.name]
def pRegion (x : SX) : P Region := do
  match ← pTag "region" x with
  | [n, sp, b, s, d] =>
    pure { name := ← pName n, space := ← pName sp, base := ← pNat b, size := ← pNat s,
           dev := ← pEnum "a device" Dev.all Dev.name d }
  | _ => bad "a region" x

def Platform.toSX (p : Platform) : SX :=
  tag "platform" [tag "regions" (p.regions.map Region.toSX), tag "reset-pc" [shex p.resetPc]]
def pPlatform (x : SX) : P Platform := do
  match ← pTag "platform" x with
  | [rs, pc] => pure { regions := ← pTagList "regions" pRegion rs, resetPc := ← pNat (← pKv "reset-pc" pc) }
  | _ => bad "a platform part" x

def Hints.toSX (h : Hints) : SX :=
  tag "hints" [tag "hot" (h.hot.map sname), tag "plain-ram" (h.plainRam.map sname),
    tag "block-ends" (h.blockEnds.map sname), tag "invalidates" (h.invalidates.map sname)]
def pHints (x : SX) : P Hints := do
  match ← pTag "hints" x with
  | [h, p, b, i] =>
    pure { hot := ← pTagList "hot" pName h, plainRam := ← pTagList "plain-ram" pName p,
           blockEnds := ← pTagList "block-ends" pName b, invalidates := ← pTagList "invalidates" pName i }
  | _ => bad "a hints part" x

/-! ## Descriptions and modules -/

def IsaDesc.toSX (d : IsaDesc) : SX :=
  tag "isa" [d.config.toSX, d.state.toSX, d.decode.toSX, d.sem.toSX, d.control.toSX, d.platform.toSX, d.hints.toSX]

def IsaDesc.ofSX (f : Nat) (x : SX) : P IsaDesc := do
  match ← pTag "isa" x with
  | [c, s, dc, sm, ct, p, h] =>
    pure { config := ← pConfig c, state := ← pState f s, decode := ← pDecode dc, sem := ← pSemantics f sm,
           control := ← pControl f ct, platform := ← pPlatform p, hints := ← pHints h }
  | _ => bad "an ISA description" x

def Module.toSX (m : Module) : SX :=
  tag "module" [sname m.name, tag "params" (m.params.map Param.toSX), tag "files" (m.files.map RegFile.toSX),
    tag "scalars" (m.scalars.map Scalar.toSX), tag "effects" (m.effs.map Eff.toSX),
    tag "patterns" (m.patterns.map Pattern.toSX), tag "illegal" (m.illegal.map Enc.toSX),
    tag "kinds" (m.kinds.map Kind.toSX), tag "fns" (m.fns.map Fn.toSX), tag "causes" (m.causes.map Cause.toSX),
    tag "hooks" (m.hooks.map Hook.toSX)]

def Module.ofSX (f : Nat) (x : SX) : P Module := do
  match ← pTag "module" x with
  | [n, ps, fs, ss, es, pts, il, ks, fns, cs, hs] =>
    pure { name := ← pName n, params := ← pTagList "params" pParam ps, files := ← pTagList "files" pRegFile fs,
           scalars := ← pTagList "scalars" pScalar ss, effs := ← pTagList "effects" (pEff f) es,
           patterns := ← pTagList "patterns" pPattern pts, illegal := ← pTagList "illegal" pEnc il,
           kinds := ← pTagList "kinds" (pKind f) ks, fns := ← pTagList "fns" (pFn f) fns,
           causes := ← pTagList "causes" pCause cs, hooks := ← pTagList "hooks" (pHook f) hs }
  | _ => bad "an extension module" x

/-- A description as the characters of its text. -/
def IsaDesc.renderChars (d : IsaDesc) : List Char := SX.pretty 0 d.toSX ++ ['\n']

/-- **A description as text.** -/
def IsaDesc.render (d : IsaDesc) : String := String.ofList d.renderChars

/-- The description the characters of a text denote. -/
def IsaDesc.parseChars (cs : List Char) : Except String IsaDesc := do
  let (x, f) ← SX.readChars cs
  IsaDesc.ofSX f x

/-- **The description a text denotes.** -/
def IsaDesc.parse (s : String) : Except String IsaDesc := IsaDesc.parseChars s.toList

def IsaDesc.parse? (s : String) : Option IsaDesc := (IsaDesc.parse s).toOption

/-- Reading a rendered description reads its characters (so the kernel decides a round trip on
characters, never converting a long `String`). -/
theorem IsaDesc.parse?_render (d : IsaDesc) : IsaDesc.parse? d.render = (IsaDesc.parseChars d.renderChars).toOption := by
  simp only [IsaDesc.parse?, IsaDesc.parse, IsaDesc.render, String.toList_ofList]

/-- A module as the characters of its text. -/
def Module.renderChars (m : Module) : List Char := SX.pretty 0 m.toSX ++ ['\n']

/-- A module as text. -/
def Module.render (m : Module) : String := String.ofList m.renderChars

def Module.parseChars (cs : List Char) : Except String Module := do
  let (x, f) ← SX.readChars cs
  Module.ofSX f x

/-- The module a text denotes. -/
def Module.parse (s : String) : Except String Module := Module.parseChars s.toList

def Module.parse? (s : String) : Option Module := (Module.parse s).toOption

theorem Module.parse?_render (m : Module) : Module.parse? m.render = (Module.parseChars m.renderChars).toOption := by
  simp only [Module.parse?, Module.parse, Module.render, String.toList_ofList]

end LIFT.Desc
