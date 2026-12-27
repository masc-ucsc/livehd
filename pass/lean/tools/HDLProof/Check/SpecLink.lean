/-
`Check.SpecLink` -- a spec model written by hand in Lean, tied to the spec certificate the checkers
read.

Every verdict about a spec certificate `DS` speaks of `specOf DS sp`, the channel spec the certificate
denotes. `specOf` is defined through the certificate's semantics, so it is `noncomputable` and no
property of it can be read by evaluation. This checker ties it to a model written by hand, a
`SpecModel`: registers of declared widths and, per channel, the allowed bit, the presented words and
each register's next value, as exact integer expressions (`ME`) over the registers and the event's
response words. `SpecModel.toSpec` is the model as a `Theory.Spec` of the same types as `specOf`, and
it is computable: its events evaluate in the kernel.

The check (`runSpecLinkOf`): from a FREE spec state of the declared shape and FREE response words, per
channel, one obligation per item:
- `allow c`: the certificate's allowed bit (responses at 0, as `specOf` reads it) is not the model's;
- `out c j`: the certificate's observed word `j` (responses at 0) is not the model's word `j`;
- `next c k`: register `k` after the event (with the free responses) is not the model's next value of
  register `k`, taken modulo its width.
Each obligation is refuted by an untrusted solver and its LRAT proof checked (`checkUnsat`).

`runSpecLinkOf_sound`: when the check passes, `SpecLinkOK`: on every normalized state of the declared
shape the two specs agree, event by event: the same allowed bit, the same presented words, the same
next state (`specOf DS sp` and `M.toSpec` are equal there). `SpecLinkOK.valid_iff`, `run_eq`,
`annot_eq`: along any run from such a state, the same events are allowed and the same states and
words are reached; `SpecLinkOK.exec_refines`: a run that refines `specOf` through normalized states
refines the model. So a lemma proved of the model by evaluation holds of the certificate's spec.

The model reaches the native checker as text (`SpecModel.render`, `SpecModel.parse`, an S-expression
per channel); an F1 file states the verdict on the hand-written Lean constant and ties it to the text
the check read by the build-time guard `SpecModel.parseIs`.

Mathlib-free.
-/
import HDLProof.Check.RefMapRef
import LeanSemanticPrimitives.Projection.AxiomGate

open Projection
namespace HDLProof.Check
open HDLProof.Sym HDLProof.Kit Std.Tactic.BVDecide Projection.MemProjection Projection.Hw
  Projection.HwMem Compiler

/-! ## Model expressions -/

/-- A model expression: an exact integer over the registers (each its unsigned value) and the
event's response words (each its unsigned value at its input's width). Comparisons give 1 or 0;
`ite c a b` is `a` when `c` is not 0; `wrap w a` is `a` modulo `2^w`. -/
inductive ME where
  | lit  (z : Int)
  | reg  (k : Nat)
  | resp (k : Nat)
  | add  (a b : ME)
  | sub  (a b : ME)
  | mul  (a b : ME)
  | eq   (a b : ME)
  | lt   (a b : ME)
  | ite  (c a b : ME)
  | wrap (w : Nat) (a : ME)
  deriving Repr, Inhabited, DecidableEq

namespace ME

/-- The value of an expression: `rv` the registers' values, `pv` the response words' (a missing one
reads 0). -/
def ev (rv pv : List Int) : ME → Int
  | lit z => z
  | reg k => rv.getD k 0
  | resp k => pv.getD k 0
  | add a b => a.ev rv pv + b.ev rv pv
  | sub a b => a.ev rv pv - b.ev rv pv
  | mul a b => a.ev rv pv * b.ev rv pv
  | eq a b => if a.ev rv pv = b.ev rv pv then 1 else 0
  | lt a b => if a.ev rv pv < b.ev rv pv then 1 else 0
  | ite c a b => if c.ev rv pv ≠ 0 then a.ev rv pv else b.ev rv pv
  | wrap w a => a.ev rv pv % 2 ^ w

/-- 1 when `a` is 0, else 0. -/
def not (a : ME) : ME := eq a (lit 0)
/-- 1 when `a` and `b` differ, else 0. -/
def ne (a b : ME) : ME := ite (eq a b) (lit 0) (lit 1)
/-- 1 when both are not 0, else 0. -/
def and (a b : ME) : ME := ite a (ite b (lit 1) (lit 0)) (lit 0)
/-- 1 when either is not 0, else 0. -/
def or (a b : ME) : ME := ite a (lit 1) (ite b (lit 1) (lit 0))
/-- 1 when `a ≤ b`, else 0. -/
def le (a b : ME) : ME := not (lt b a)
/-- `a + 1` modulo `2^w`. -/
def inc (w : Nat) (a : ME) : ME := wrap w (add a (lit 1))
/-- `a - 1` modulo `2^w`. -/
def dec (w : Nat) (a : ME) : ME := wrap w (sub a (lit 1))
/-- `xs[i]` when `sel = i` (the last one otherwise): a chain of `ite`. -/
def pick (sel : ME) : List ME → ME
  | [] => lit 0
  | [x] => x
  | x :: xs => ite (eq sel (lit 0)) x (pick (sub sel (lit 1)) xs)

/-- The symbolic value: each register and response word an exact integer (`SInt`), a missing one 0. -/
def sym (rl pl : List SInt) : ME → SInt
  | lit z => SInt.lit z
  | reg k => rl.getD k (SInt.lit 0)
  | resp k => pl.getD k (SInt.lit 0)
  | add a b => (a.sym rl pl).add (b.sym rl pl)
  | sub a b => (a.sym rl pl).sub (b.sym rl pl)
  | mul a b => (a.sym rl pl).mul (b.sym rl pl)
  | eq a b => SInt.mux (SInt.eq (a.sym rl pl) (b.sym rl pl)) (SInt.lit 1) (SInt.lit 0)
  | lt a b => SInt.mux (SInt.lt (a.sym rl pl) (b.sym rl pl)) (SInt.lit 1) (SInt.lit 0)
  | ite c a b => SInt.mux (notE (SInt.eq (c.sym rl pl) (SInt.lit 0))) (a.sym rl pl) (b.sym rl pl)
  | wrap w a => SInt.ofUint (SInt.toBits (a.sym rl pl) w)

theorem toNat_ofInt_cast (w : Nat) (z : Int) : (((BitVec.ofInt w z).toNat : Nat) : Int) = z % 2 ^ w := by
  rw [BitVec.toNat_ofInt]
  have hp : (0 : Int) < ((2 ^ w : Nat) : Int) := Int.natCast_pos.mpr (Nat.two_pow_pos w)
  rw [Int.toNat_of_nonneg (Int.emod_nonneg _ (by omega))]
  simp [Int.natCast_pow]

/-- **The symbolic value is the value**, under any assignment that gives the registers and the
response words their values. -/
theorem sym_sound {σ : Asg} {rl pl : List SInt} {rv pv : List Int}
    (hr : ∀ k, (rl.getD k (SInt.lit 0)).val σ = rv.getD k 0)
    (hp : ∀ k, (pl.getD k (SInt.lit 0)).val σ = pv.getD k 0) :
    ∀ e : ME, (e.sym rl pl).val σ = e.ev rv pv
  | lit z => SInt.val_lit σ z
  | reg k => hr k
  | resp k => hp k
  | add a b => by simp only [sym, ev, SInt.val_add, sym_sound hr hp a, sym_sound hr hp b]
  | sub a b => by simp only [sym, ev, SInt.val_sub, sym_sound hr hp a, sym_sound hr hp b]
  | mul a b => by simp only [sym, ev, SInt.val_mul, sym_sound hr hp a, sym_sound hr hp b]
  | eq a b => by
      simp only [sym, ev, SInt.val_mux, SInt.bit_eq, sym_sound hr hp a, sym_sound hr hp b, SInt.val_lit]
      by_cases h : a.ev rv pv = b.ev rv pv <;> simp [h]
  | lt a b => by
      simp only [sym, ev, SInt.val_mux, SInt.bit_lt, sym_sound hr hp a, sym_sound hr hp b, SInt.val_lit]
      by_cases h : a.ev rv pv < b.ev rv pv <;> simp [h]
  | ite c a b => by
      simp only [sym, ev, SInt.val_mux, bit_notE, SInt.bit_eq, sym_sound hr hp c, sym_sound hr hp a,
        sym_sound hr hp b, SInt.val_lit]
      by_cases h : c.ev rv pv = 0 <;> simp [h]
  | wrap w a => by
      simp only [sym, ev, SInt.val_ofUint, SInt.toBits_eq, sym_sound hr hp a]
      exact toNat_ofInt_cast w _

end ME

/-! ## The model -/

/-- One channel of a model: its response words' widths, its allowed bit (nonzero: allowed), the words
it presents (the allowed bit and the words read the registers; a response word reads 0 there, as the
spec's outputs are read before the response exists), and each register's next value (taken modulo the
register's width). -/
structure MChan where
  name  : String
  rws   : List Nat
  allow : ME
  out   : List ME
  next  : List ME
  deriving Repr, Inhabited, DecidableEq

/-- **A spec model**: the registers (name, width) in the certificate's flop order, and the channels in
the channel table's order. -/
structure SpecModel where
  regs  : List (String × Nat)
  chans : List MChan
  deriving Repr, Inhabited, DecidableEq

/-- A state's register values (unsigned). -/
def regVals (σ : StateM) : List Int := σ.flops.toList.map bv_uint

/-- The response words' values, each at its width. -/
def respVals (ws : List Nat) (rs : List Int) : List Int :=
  (List.range ws.length).map fun i => rs.getD i 0 % 2 ^ (ws.getD i 0)

namespace SpecModel

/-- The state after an event on channel `m` with response words `rs`. -/
def nextSt (M : SpecModel) (m : MChan) (σ : StateM) (rs : List Int) : StateM :=
  flopSt ((M.regs.zip m.next).map fun (r, e) => mk_bv r.2 (e.ev (regVals σ) (respVals m.rws rs)))

/-- **The model as a channel spec**, of the types of `specOf`. -/
def toSpec (M : SpecModel) : Theory.Spec StateM Nat (List Int) (List Int) where
  en σ c := match M.chans[c]? with
    | some m => m.allow.ev (regVals σ) [] != 0
    | none => false
  out σ c := match M.chans[c]? with
    | some m => m.out.map (·.ev (regVals σ) [])
    | none => []
  δ σ c rs := match M.chans[c]? with
    | some m => M.nextSt m σ rs
    | none => σ

end SpecModel

/-! ## The model as text: an S-expression per channel -/

/-- An S-expression. -/
inductive SExp where
  | atom (s : String)
  | list (xs : List SExp)
  deriving Repr, Inhabited

partial def SExp.render : SExp → String
  | .atom s => s
  | .list xs => "(" ++ " ".intercalate (xs.map SExp.render) ++ ")"

/-- The tokens of a text: `(`, `)` and the atoms between blanks. A `;` starts a comment to the end
of the line. -/
def sexpTokens (s : String) : List String := Id.run do
  let mut out : Array String := #[]
  let mut cur := ""
  let mut comment := false
  for c in s.toList do
    if comment then
      if c == '\n' then comment := false
      continue
    if c == ';' then
      if !cur.isEmpty then out := out.push cur; cur := ""
      comment := true
    else if c == '(' || c == ')' then
      if !cur.isEmpty then out := out.push cur; cur := ""
      out := out.push (String.singleton c)
    else if c == ' ' || c == '\n' || c == '\t' || c == '\r' then
      if !cur.isEmpty then out := out.push cur; cur := ""
    else cur := cur.push c
  if !cur.isEmpty then out := out.push cur
  return out.toList

mutual
/-- One S-expression from the tokens, and the rest. -/
def sexpOne : Nat → List String → Except String (SExp × List String)
  | 0, _ => .error "the model text is nested too deeply"
  | _, [] => .error "the model text ends early"
  | f + 1, "(" :: ts => do
      let (xs, rest) ← sexpMany f ts
      pure (.list xs, rest)
  | _, ")" :: _ => .error "an unmatched `)` in the model text"
  | _, t :: ts => .ok (.atom t, ts)
/-- S-expressions up to the closing `)`. -/
def sexpMany : Nat → List String → Except String (List SExp × List String)
  | 0, _ => .error "the model text is nested too deeply"
  | _, [] => .error "a `(` is never closed in the model text"
  | _, ")" :: ts => .ok ([], ts)
  | f + 1, ts => do
      let (x, r1) ← sexpOne f ts
      let (xs, r2) ← sexpMany f r1
      pure (x :: xs, r2)
end

def SExp.parse (s : String) : Except String SExp := do
  let ts := sexpTokens s
  let (x, rest) ← sexpOne (ts.length + 1) ts
  unless rest.isEmpty do throw "text after the model"
  pure x

private def natOf (s : String) : Except String Nat :=
  match s.toNat? with
  | some n => .ok n
  | none => .error s!"`{s}` is not a natural number"

private def intOf (s : String) : Except String Int :=
  match s.toInt? with
  | some n => .ok n
  | none => .error s!"`{s}` is not an integer"

namespace ME

def toSExp : ME → SExp
  | lit z => .list [.atom "lit", .atom (toString z)]
  | reg k => .list [.atom "reg", .atom (toString k)]
  | resp k => .list [.atom "resp", .atom (toString k)]
  | add a b => .list [.atom "add", a.toSExp, b.toSExp]
  | sub a b => .list [.atom "sub", a.toSExp, b.toSExp]
  | mul a b => .list [.atom "mul", a.toSExp, b.toSExp]
  | eq a b => .list [.atom "eq", a.toSExp, b.toSExp]
  | lt a b => .list [.atom "lt", a.toSExp, b.toSExp]
  | ite c a b => .list [.atom "ite", c.toSExp, a.toSExp, b.toSExp]
  | wrap w a => .list [.atom "wrap", .atom (toString w), a.toSExp]

partial def ofSExp : SExp → Except String ME
  | .list [.atom "lit", .atom z] => return lit (← intOf z)
  | .list [.atom "reg", .atom k] => return reg (← natOf k)
  | .list [.atom "resp", .atom k] => return resp (← natOf k)
  | .list [.atom "add", a, b] => return add (← ofSExp a) (← ofSExp b)
  | .list [.atom "sub", a, b] => return sub (← ofSExp a) (← ofSExp b)
  | .list [.atom "mul", a, b] => return mul (← ofSExp a) (← ofSExp b)
  | .list [.atom "eq", a, b] => return eq (← ofSExp a) (← ofSExp b)
  | .list [.atom "lt", a, b] => return lt (← ofSExp a) (← ofSExp b)
  | .list [.atom "ite", c, a, b] => return ite (← ofSExp c) (← ofSExp a) (← ofSExp b)
  | .list [.atom "wrap", .atom w, a] => return wrap (← natOf w) (← ofSExp a)
  | x => throw s!"not a model expression: {x.render}"

end ME

private def atomOf : SExp → Except String String
  | .atom s => .ok s
  | x => .error s!"not a name: {x.render}"

namespace MChan

def toSExp (m : MChan) : SExp :=
  .list [.atom "chan", .atom m.name, .list (.atom "rws" :: m.rws.map (.atom ∘ toString)),
    .list [.atom "allow", m.allow.toSExp], .list (.atom "out" :: m.out.map ME.toSExp),
    .list (.atom "next" :: m.next.map ME.toSExp)]

def ofSExp : SExp → Except String MChan
  | .list [.atom "chan", .atom n, .list (.atom "rws" :: ws), .list [.atom "allow", a],
      .list (.atom "out" :: os), .list (.atom "next" :: ns)] => do
      let ws ← ws.mapM fun w => do natOf (← atomOf w)
      return { name := n, rws := ws, allow := ← ME.ofSExp a, out := ← os.mapM ME.ofSExp,
               next := ← ns.mapM ME.ofSExp }
  | x => throw s!"not a channel: {x.render.take 200}"

end MChan

namespace SpecModel

/-- The model as text: `(model (regs (<name> <width>) ...)` then one `(chan ...)` per line, `)`. -/
def render (M : SpecModel) : String :=
  let regs := SExp.list (.atom "regs" :: M.regs.map fun (n, w) => .list [.atom n, .atom (toString w)])
  "(model " ++ regs.render ++ "\n" ++ String.join (M.chans.map fun m => "  " ++ m.toSExp.render ++ "\n") ++ ")\n"

/-- The model a text denotes. -/
def parse (s : String) : Except String SpecModel := do
  match ← SExp.parse s with
  | .list (.atom "model" :: .list (.atom "regs" :: rs) :: cs) =>
      let regs ← rs.mapM fun r => match r with
        | .list [.atom n, .atom w] => do pure (n, ← natOf w)
        | x => throw s!"not a register: {x.render}"
      return { regs, chans := ← cs.mapM MChan.ofSExp }
  | _ => throw "not a model: `(model (regs ...) (chan ...) ...)`"

/-- The text denotes exactly `M`: the build-time tie of an F1 file between the text the check read
and the hand-written constant its statement names. -/
def parseIs (s : String) (M : SpecModel) : Bool :=
  match parse s with
  | .ok M' => M' == M
  | .error _ => false

end SpecModel

/-! ## The check -/

/-- The registers of the free spec state as exact integers (their unsigned values). -/
def regsS (sp : RefMapSpec) : Option (List SInt) :=
  (List.range sp.LS.fws.length).mapM fun k =>
    (flopE (stateVar sp.LS 0) k).map fun x => SInt.ofUint x.2

/-- The free response words as exact integers. -/
def respS (ws : List Nat) (k0 : Nat) : List SInt := (respLeaves ws k0).map fun l => SInt.ofUint l.2

/-- One channel's run from a free state: the next state with free response words, and the outputs
with the response words at 0. -/
def linkRun (DS : DesignCert) (RS : Stepper) (sp : RefMapSpec) (ch : ChanS) :
    Except String (SVal × SVal × SymSt) :=
  let L := layoutSize sp.LS
  let ws := respWs sp.specInW ch
  match specInS sp.specInW ch (respLeaves ws L) with
  | none => .error "a response input's width"
  | some sIn =>
    match specEvalS DS RS sp ⟨L + ws.length, #[]⟩ (stateVar sp.LS 0) sIn with
    | .error m => .error m
    | .ok (σn, _, st1) =>
      match specEvalS DS RS sp st1 (stateVar sp.LS 0) (specIn0S sp.specInW ch) with
      | .error m => .error m
      | .ok (_, oZ, st2) => .ok (σn, oZ, st2)

inductive LTarget where
  | allow (c : Nat)
  | out (c j : Nat)
  | next (c k : Nat)
  deriving Repr, Inhabited, DecidableEq

def targetsSL (sp : RefMapSpec) : List LTarget :=
  (List.range sp.chans.length).flatMap fun c =>
    match sp.chans[c]? with
    | some ch => [.allow c] ++ (List.range ch.obsOut.length).map (.out c)
        ++ (List.range sp.LS.fws.length).map (.next c)
    | none => []

/-- A target's obligation. -/
def slObl (DS : DesignCert) (RS : Stepper) (sp : RefMapSpec) (M : SpecModel) : LTarget → Option BVLogicalExpr
  | .allow c => do
      let ch ← sp.chans[c]?
      let m ← M.chans[c]?
      let rl ← regsS sp
      match linkRun DS RS sp ch with
      | .ok (_, oZ, st) =>
          if scopedB st then
            let al ← propOf oZ ch.allow
            let ma := advLit (notE (SInt.eq (m.allow.sym rl []) (SInt.lit 0)))
            pure (coi st (.not (.gate .beq al ma)))
          else none
      | .error _ => none
  | .out c j => do
      let ch ← sp.chans[c]?
      let m ← M.chans[c]?
      let rl ← regsS sp
      let o ← ch.obsOut[j]?
      let e ← m.out[j]?
      match linkRun DS RS sp ch with
      | .ok (_, oZ, st) =>
          if scopedB st then
            let x ← outLeaf oZ o
            pure (coi st (.not (advLit (SInt.eq (e.sym rl []) (SInt.ofUint x.2)))))
          else none
      | .error _ => none
  | .next c k => do
      let ch ← sp.chans[c]?
      let m ← M.chans[c]?
      let rl ← regsS sp
      let w ← sp.LS.fws[k]?
      let e ← m.next[k]?
      match linkRun DS RS sp ch with
      | .ok (σn, _, st) =>
          if scopedB st then
            let y ← flopE σn k
            let pl := respS (respWs sp.specInW ch) (layoutSize sp.LS)
            pure (coi st (.not (eqBvE ⟨w, SInt.toBits (e.sym rl pl) w⟩ y)))
          else none
      | .error _ => none

/-- The model's shape is the certificate's: the registers' widths, the channels, each channel's
response widths, presented words and next values. -/
def shapeSL (sp : RefMapSpec) (M : SpecModel) : Bool :=
  M.regs.map (·.2) == sp.LS.fws && M.chans.length == sp.chans.length
    && (List.range sp.chans.length).all fun c => match sp.chans[c]?, M.chans[c]? with
      | some ch, some m => m.rws == respWs sp.specInW ch && m.out.length == ch.obsOut.length
          && m.next.length == sp.LS.fws.length
      | _, _ => false

/-- **The spec link check.** `pfs[i]` is the proof of `targetsSL sp`'s `i`-th target. -/
def runSpecLinkOf (DS : DesignCert) (RS : Stepper) (sp : RefMapSpec) (M : SpecModel)
    (pfs : List ByteArray) : Bool :=
  specSideOK DS sp && sp.LS.mds.isEmpty && shapeSL sp M
    && (targetsSL sp).zipIdx.all fun (t, i) =>
      match slObl DS RS sp M t with
      | some φ => checkUnsat φ (pfs.getD i ByteArray.empty)
      | none => false

/-! ## Soundness -/

/-- **What a passed check says**: on every normalized state of the declared shape, the certificate's
spec and the model allow the same events, present the same words and reach the same state; and the
certificate's spec keeps the states normalized. -/
structure SpecLinkOK (DS : DesignCert) (sp : RefMapSpec) (M : SpecModel) : Prop where
  en   : ∀ σ c, SpecNorm sp σ → (specOf DS sp).en σ c = M.toSpec.en σ c
  out  : ∀ σ c, SpecNorm sp σ → (specOf DS sp).out σ c = M.toSpec.out σ c
  δ    : ∀ σ c rs, SpecNorm sp σ → (specOf DS sp).δ σ c rs = M.toSpec.δ σ c rs
  pres : ∀ σ c rs, SpecNorm sp σ → SpecNorm sp ((specOf DS sp).δ σ c rs)

theorem sl_parts {DS : DesignCert} {RS : Stepper} {sp : RefMapSpec} {M : SpecModel} {pfs : List ByteArray}
    (h : runSpecLinkOf DS RS sp M pfs = true) :
    specSideOK DS sp = true ∧ sp.LS.mds = [] ∧ shapeSL sp M = true
    ∧ ∀ t ∈ targetsSL sp, ∃ φ, slObl DS RS sp M t = some φ ∧ BVLogicalExpr.Unsat φ := by
  unfold runSpecLinkOf at h
  simp only [Bool.and_eq_true, List.isEmpty_iff] at h
  obtain ⟨⟨⟨hside, hmd⟩, hsh⟩, hall⟩ := h
  refine ⟨hside, hmd, hsh, fun t ht => ?_⟩
  obtain ⟨i, hi, rfl⟩ := List.getElem_of_mem ht
  have h2 := (List.all_eq_true.mp hall) ((targetsSL sp)[i], i)
    (List.mem_zipIdx_iff_getElem?.mpr (by simp))
  simp only at h2
  cases ho : slObl DS RS sp M (targetsSL sp)[i] with
  | none => rw [ho] at h2; cases h2
  | some φ => rw [ho] at h2; exact ⟨φ, rfl, checkUnsat_sound h2⟩

theorem shape_parts {sp : RefMapSpec} {M : SpecModel} (h : shapeSL sp M = true) :
    M.regs.map (·.2) = sp.LS.fws ∧ M.chans.length = sp.chans.length
    ∧ ∀ (c : Nat) (ch : ChanS), sp.chans[c]? = some ch → ∃ m : MChan, M.chans[c]? = some m ∧ m.rws = respWs sp.specInW ch
      ∧ m.out.length = ch.obsOut.length ∧ m.next.length = sp.LS.fws.length := by
  unfold shapeSL at h
  simp only [Bool.and_eq_true, beq_iff_eq] at h
  obtain ⟨⟨hr, hl⟩, hall⟩ := h
  refine ⟨hr, hl, fun c ch hch => ?_⟩
  have hc : c < sp.chans.length := (List.getElem?_eq_some_iff.mp hch).1
  have hm : c < M.chans.length := by omega
  have h2 := List.all_eq_true.mp hall c (List.mem_range.mpr hc)
  rw [hch, List.getElem?_eq_getElem hm] at h2
  simp only [Bool.and_eq_true, beq_iff_eq] at h2
  exact ⟨_, List.getElem?_eq_getElem hm, h2.1.1, h2.1.2, h2.2⟩

theorem chans_none {sp : RefMapSpec} {M : SpecModel} (h : shapeSL sp M = true) {c : Nat}
    (hc : sp.chans[c]? = none) : M.chans[c]? = none := by
  have hl := (shape_parts h).2.1
  rw [List.getElem?_eq_none_iff] at hc ⊢
  omega

theorem mem_target {sp : RefMapSpec} {c : Nat} {ch : ChanS} (hch : sp.chans[c]? = some ch) :
    LTarget.allow c ∈ targetsSL sp ∧ (∀ j, j < ch.obsOut.length → LTarget.out c j ∈ targetsSL sp)
    ∧ (∀ k, k < sp.LS.fws.length → LTarget.next c k ∈ targetsSL sp) := by
  have hc : c < sp.chans.length := (List.getElem?_eq_some_iff.mp hch).1
  have mem : ∀ t, t ∈ ([LTarget.allow c] ++ (List.range ch.obsOut.length).map (.out c)
      ++ (List.range sp.LS.fws.length).map (.next c)) → t ∈ targetsSL sp := by
    intro t ht
    simp only [targetsSL, List.mem_flatMap, List.mem_range]
    exact ⟨c, hc, by rw [hch]; exact ht⟩
  refine ⟨mem _ (by simp), fun j hj => mem _ (by simp [hj]), fun k hk => mem _ (by simp [hk])⟩

theorem regVals_length {sp : RefMapSpec} {σ : StateM} (h : SpecSt sp σ) :
    (regVals σ).length = sp.LS.fws.length := by
  have := congrArg List.length h.2
  simp only [List.length_map] at this
  simp [regVals, this]

/-- The free registers denote the state's register values. -/
theorem regsS_val {σa : Asg} {sp : RefMapSpec} {σ : StateM} {rl : List SInt} (h : regsS sp = some rl)
    (hS : SRel σa (stateVar sp.LS 0) (StateM.encStateM σ)) (hst : SpecSt sp σ) :
    ∀ k, (rl.getD k (SInt.lit 0)).val σa = (regVals σ).getD k 0 := by
  obtain ⟨hl, hf⟩ := mapM_range_spec _ rl h
  intro k
  rcases Nat.lt_or_ge k rl.length with hk | hk
  · have hfk := hf k hk
    simp only [Option.map_eq_some_iff] at hfk
    obtain ⟨⟨w, e⟩, he, hx⟩ := hfk
    obtain ⟨b, hb, _, hu⟩ := flopE_sound hS he
    have hx' : rl[k] = SInt.ofUint e := hx.symm
    rw [List.getD_eq_getElem?_getD, List.getElem?_eq_getElem hk, Option.getD_some, hx',
      SInt.val_ofUint]
    simp only [regVals, List.getD_eq_getElem?_getD, List.getElem?_map]
    rw [show σ.flops.toList[k]? = some b by simpa using hb]
    simp [hu]
  · rw [List.getD_eq_getElem?_getD, List.getElem?_eq_none hk, Option.getD_none, SInt.val_lit]
    rw [List.getD_eq_getElem?_getD, List.getElem?_eq_none (by rw [regVals_length hst]; omega)]
    rfl

theorem respLeaves_length : ∀ (ws : List Nat) (k0 : Nat), (respLeaves ws k0).length = ws.length
  | [], _ => rfl
  | _ :: ws, k0 => by simp [respLeaves, respLeaves_length ws (k0 + 1)]

/-- The free response words denote the response words' values at their widths. -/
theorem respS_val {σa : Asg} {ws : List Nat} {rs : List Int} {k0 : Nat}
    (h : LeavesRel σa (respLeaves ws k0) (respBVs ws rs)) :
    ∀ k, ((respS ws k0).getD k (SInt.lit 0)).val σa = (respVals ws rs).getD k 0 := by
  intro k
  have hlen : (respLeaves ws k0).length = ws.length := respLeaves_length ws k0
  rcases Nat.lt_or_ge k ws.length with hk | hk
  · have hk' : k < (respLeaves ws k0).length := by omega
    obtain ⟨b, hb, hlb⟩ := LeavesRel.get h (List.getElem?_eq_getElem hk')
    simp only [respS, List.getD_eq_getElem?_getD, List.getElem?_map, List.getElem?_eq_getElem hk',
      Option.map_some, Option.getD_some, SInt.val_ofUint]
    rw [← hlb.2]
    simp only [respBVs, List.getElem?_map, List.getElem?_range hk, Option.map_some] at hb
    simp only [respVals, List.getElem?_map, List.getElem?_range hk, Option.map_some, Option.getD_some]
    rw [← Option.some.inj hb, bv_uint_mk_bv]
  · simp only [respS, List.getD_eq_getElem?_getD, List.getElem?_map,
      List.getElem?_eq_none (show (respLeaves ws k0).length ≤ k by omega), Option.map_none,
      Option.getD_none, SInt.val_lit]
    simp [respVals, List.getElem?_eq_none (show (List.range ws.length).length ≤ k by simp; omega)]

theorem respVals_nil (σa : Asg) : ∀ k, (([] : List SInt).getD k (SInt.lit 0)).val σa = ([] : List Int).getD k 0 := by
  intro k; simp [SInt.val_lit]

section
variable {DS : DesignCert} {RS : Stepper} {sp : RefMapSpec}

theorem linkRun_facts (hrS : MemResidual DS RS) (hAS : admitsWB DS = true)
    (hside : specSideOK DS sp = true) (hmd : sp.LS.mds = []) {ch : ChanS} {σn oZ : SVal} {st : SymSt}
    (h : linkRun DS RS sp ch = .ok (σn, oZ, st)) (hsc : scopedB st = true) {σC : StateM}
    (hσ : SpecNorm sp σC) (rs : List Int) :
    ∃ σa, st.Consistent σa ∧ SRel σa (stateVar sp.LS 0) (StateM.encStateM σC)
      ∧ LeavesRel σa (respLeaves (respWs sp.specInW ch) (layoutSize sp.LS)) (respBVs (respWs sp.specInW ch) rs)
      ∧ SRel σa σn (StateM.encStateM (specStep DS sp σC ch rs))
      ∧ SRel σa oZ (encBVs (specOuts DS sp σC ch [])) := by
  unfold linkRun at h
  simp only at h
  split at h
  · cases h
  · rename_i sIn hIn
    split at h
    · cases h
    · rename_i r1 x1 st1 h1
      split at h
      · cases h
      · rename_i r2 x2 st2 h2
        simp only [Except.ok.injEq, Prod.mk.injEq] at h
        obtain ⟨rfl, rfl, rfl⟩ := h
        have e2 := specEvalS_extends h2
        have e1 := (specEvalS_extends h1).trans e2
        let ws := respWs sp.specInW ch
        let xs := stateVals σC ++ (respBVs ws rs).map pbvOf
        have hxl : xs.length = st2.base := by
          rw [← e1.1, List.length_append, stateVals_length (stMatches_of_specSt hmd hσ.1),
            List.length_map, respBVs_length]
        obtain ⟨hc, hag⟩ := extendSt_agree hxl hsc
        rw [AgreeAt_append, stateVals_length (stMatches_of_specSt hmd hσ.1), Nat.zero_add] at hag
        have hS := stateVar_rel (stMatches_of_specSt hmd hσ.1) hag.1
        have hRl := resp_rel hag.2
        have rIn := specInS_rel hRl hIn
        rw [specIn_respBVs] at rIn
        refine ⟨_, hc, hS, hRl, ?_, ?_⟩
        · exact (specEvalS_sound hrS hAS hside hc h1 e2 hσ.1 hS rIn).1
        · exact (specEvalS_sound hrS hAS hside hc h2 (.refl _) hσ.1 hS
            (specIn0S_rel _ sp.specInW ch)).2

theorem normBV_mk_bv' (w : Nat) (z : Int) : normBV (mk_bv w z) = mk_bv w z := by
  unfold normBV mk_bv bv_uint
  simp

/-- The model's next state is a normalized state of the declared shape. -/
theorem nextSt_norm {M : SpecModel} {m : MChan} (hr : M.regs.map (·.2) = sp.LS.fws)
    (hn : m.next.length = sp.LS.fws.length) (σ : StateM) (rs : List Int) :
    SpecNorm sp (M.nextSt m σ rs) := by
  have hlen : M.regs.length = m.next.length := by
    have := congrArg List.length hr; simp at this; omega
  refine ⟨⟨rfl, ?_⟩, ?_⟩
  · simp only [SpecModel.nextSt, flopSt, List.toList_toArray, List.map_map]
    rw [← hr]
    apply List.ext_getElem (by simp [hlen])
    intro i h1 h2
    simp [mk_bv]
  · simp only [SpecModel.nextSt, flopSt, List.toList_toArray, List.map_map]
    apply List.map_congr_left
    intro p _
    exact normBV_mk_bv' _ _

/-- **The spec link check is sound.** -/
theorem runSpecLinkOf_sound {M : SpecModel} {pfs : List ByteArray} (hrS : MemResidual DS RS)
    (hAS : admitsWB DS = true) (h : runSpecLinkOf DS RS sp M pfs = true) : SpecLinkOK DS sp M := by
  obtain ⟨hside, hmd, hsh, hall⟩ := sl_parts h
  obtain ⟨hreg, _, hch⟩ := shape_parts hsh
  -- a target's facts at a state: the run's assignment, the registers and response words related
  have facts : ∀ (t : LTarget) (c : Nat) (ch : ChanS), sp.chans[c]? = some ch → t ∈ targetsSL sp →
      ∃ φ, slObl DS RS sp M t = some φ ∧ BVLogicalExpr.Unsat φ := fun t _ _ _ ht => hall t ht
  refine ⟨?_, ?_, ?_, ?_⟩
  -- the allowed bit
  · intro σ c hσ
    cases hc : sp.chans[c]? with
    | none =>
      simp only [specOf, SpecModel.toSpec, hc, chans_none hsh hc]
    | some ch =>
      obtain ⟨m, hm, _, _, _⟩ := hch c ch hc
      obtain ⟨φ, hφ, hU⟩ := facts _ c ch hc (mem_target hc).1
      simp only [slObl, hc, hm, Option.bind_eq_bind, Option.bind_some] at hφ
      cases hrl : regsS sp with
      | none => rw [hrl] at hφ; cases hφ
      | some rl =>
        rw [hrl] at hφ
        simp only [Option.bind_some] at hφ
        split at hφ
        · rename_i σn oZ st hrun
          split at hφ
          · rename_i hsc
            simp only [Option.bind_eq_some_iff, Option.pure_def, Option.some.injEq] at hφ
            obtain ⟨al, hal, hφ⟩ := hφ
            obtain ⟨σa, hcons, hS, _, _, rZ⟩ := linkRun_facts hrS hAS hside hmd hrun hsc hσ []
            have hb := bad_false_of hcons hφ hU
            simp only [Bool.not_eq_false', BVLogicalExpr.eval, BoolExpr.eval, Gate.eval,
              beq_iff_eq] at hb
            rw [show (BoolExpr.eval (fun a => BVPred.eval σa a) al) = al.eval σa from rfl,
              propOf_sound rZ hal] at hb
            simp only [specOf, SpecModel.toSpec, hc, hm]
            rw [hb]
            have hv := ME.sym_sound (regsS_val hrl hS hσ.1) (respVals_nil σa) m.allow
            show (advLit _).eval σa = _
            rw [eval_advLit, bit_notE, SInt.bit_eq, hv, SInt.val_lit]
            by_cases h0 : m.allow.ev (regVals σ) [] = 0 <;> simp [h0]
          · cases hφ
        · cases hφ
  -- the presented words
  · intro σ c hσ
    cases hc : sp.chans[c]? with
    | none =>
      simp only [specOf, SpecModel.toSpec, hc, chans_none hsh hc]
    | some ch =>
      obtain ⟨m, hm, _, hol, _⟩ := hch c ch hc
      simp only [specOf, SpecModel.toSpec, hc, hm, outVals]
      apply List.ext_getElem (by simp [hol])
      intro j h1 h2
      simp only [List.length_map] at h1 h2
      obtain ⟨φ, hφ, hU⟩ := facts _ c ch hc ((mem_target hc).2.1 j h1)
      simp only [slObl, hc, hm, Option.bind_eq_bind, Option.bind_some,
        List.getElem?_eq_getElem h1, List.getElem?_eq_getElem h2] at hφ
      cases hrl : regsS sp with
      | none => rw [hrl] at hφ; cases hφ
      | some rl =>
        rw [hrl] at hφ
        simp only [Option.bind_some] at hφ
        split at hφ
        · rename_i σn oZ st hrun
          split at hφ
          · rename_i hsc
            simp only [Option.bind_eq_some_iff, Option.pure_def, Option.some.injEq] at hφ
            obtain ⟨x, hx, hφ⟩ := hφ
            obtain ⟨σa, hcons, hS, _, _, rZ⟩ := linkRun_facts hrS hAS hside hmd hrun hsc hσ []
            have hb := bad_false_of hcons hφ hU
            simp only [eval_not, Bool.not_eq_false', eval_advLit, SInt.bit_eq, decide_eq_true_eq,
              SInt.val_ofUint] at hb
            obtain ⟨b, hbo, hlb⟩ := outLeaf_sound rZ hx
            have hv := ME.sym_sound (regsS_val hrl hS hσ.1) (respVals_nil σa) m.out[j]
            rw [hv] at hb
            simp only [List.getElem_map, Array.getD_eq_getD_getElem?, hbo, Option.getD_some]
            rw [hb, hlb.2]
          · cases hφ
        · cases hφ
  -- the next state
  · intro σ c rs hσ
    cases hc : sp.chans[c]? with
    | none =>
      simp only [specOf, SpecModel.toSpec, hc, chans_none hsh hc]
    | some ch =>
      obtain ⟨m, hm, hrw, _, hnl⟩ := hch c ch hc
      simp only [specOf, SpecModel.toSpec, hc, hm]
      apply specNorm_ext (specStep_norm hAS hside hσ ch rs) (nextSt_norm hreg hnl σ rs)
      intro k hk
      have hkn : k < m.next.length := by omega
      have hkr : k < M.regs.length := by
        have := congrArg List.length hreg; simp at this; omega
      obtain ⟨φ, hφ, hU⟩ := facts _ c ch hc ((mem_target hc).2.2 k hk)
      simp only [slObl, hc, hm, Option.bind_eq_bind, Option.bind_some,
        List.getElem?_eq_getElem hk, List.getElem?_eq_getElem hkn] at hφ
      cases hrl : regsS sp with
      | none => rw [hrl] at hφ; cases hφ
      | some rl =>
        rw [hrl] at hφ
        simp only [Option.bind_some] at hφ
        split at hφ
        · rename_i σn oZ st hrun
          split at hφ
          · rename_i hsc
            simp only [Option.bind_eq_some_iff, Option.pure_def, Option.some.injEq] at hφ
            obtain ⟨⟨wy, ey⟩, hy, hφ⟩ := hφ
            obtain ⟨σa, hcons, hS, hRl, rN, _⟩ := linkRun_facts hrS hAS hside hmd hrun hsc hσ rs
            obtain ⟨b1, hb1, _, hu1⟩ := flopE_sound rN hy
            have hb := bad_false_of hcons hφ hU
            simp only [eval_not, Bool.not_eq_false'] at hb
            have hv : (m.next[k].sym rl (respS (respWs sp.specInW ch) (layoutSize sp.LS))).val σa
                = m.next[k].ev (regVals σ) (respVals m.rws rs) := by
              rw [hrw]; exact ME.sym_sound (regsS_val hrl hS hσ.1) (respS_val hRl) m.next[k]
            have hmx : bv_uint (mk_bv sp.LS.fws[k] (m.next[k].ev (regVals σ) (respVals m.rws rs)))
                = (((SInt.toBits (m.next[k].sym rl (respS (respWs sp.specInW ch) (layoutSize sp.LS)))
                    sp.LS.fws[k]).eval σa).toNat : Int) := by
              rw [SInt.toBits_eq, ME.toNat_ofInt_cast, bv_uint_mk_bv, hv]
            rw [eval_eqBvE hmx hu1] at hb
            have hb' : bv_uint (mk_bv sp.LS.fws[k] (m.next[k].ev (regVals σ) (respVals m.rws rs)))
                = bv_uint b1 := by simpa using hb
            refine ⟨b1, mk_bv sp.LS.fws[k] (m.next[k].ev (regVals σ) (respVals m.rws rs)), hb1, ?_, hb'.symm⟩
            have hrk : (M.regs[k]'hkr).2 = sp.LS.fws[k] := by
              have := congrArg (·[k]?) hreg
              simp only [List.getElem?_map, List.getElem?_eq_getElem hkr, List.getElem?_eq_getElem hk,
                Option.map_some, Option.some.injEq] at this
              exact this
            have hz : (M.regs.zip m.next)[k]? = some (M.regs[k]'hkr, m.next[k]'hkn) :=
              List.getElem?_zip_eq_some.mpr ⟨List.getElem?_eq_getElem hkr, List.getElem?_eq_getElem hkn⟩
            simp only [SpecModel.nextSt, flopSt, List.getElem?_toArray, List.getElem?_map, hz,
              Option.map_some, hrk]
          · cases hφ
        · cases hφ
  -- normalized states stay normalized
  · intro σ c rs hσ
    cases hc : sp.chans[c]? with
    | none => simp only [specOf, hc]; exact hσ
    | some ch => simp only [specOf, hc]; exact specStep_norm hAS hside hσ ch rs

end

/-! ## What the link gives along runs -/

namespace SpecLinkOK

variable {DS : DesignCert} {sp : RefMapSpec} {M : SpecModel} (h : SpecLinkOK DS sp M)
include h

/-- From a normalized state, the same event lists are valid runs of both specs. -/
theorem valid_iff : ∀ (u : List (Theory.Ev Nat (List Int))) (σ : StateM), SpecNorm sp σ →
    ((specOf DS sp).Valid σ u ↔ M.toSpec.Valid σ u)
  | [], _, _ => Iff.rfl
  | (c, r) :: u, σ, hσ => by
      simp only [Theory.Spec.Valid]
      rw [h.en σ c hσ, ← h.δ σ c r hσ, valid_iff u _ (h.pres σ c r hσ)]

/-- From a normalized state, both specs reach the same state. -/
theorem run_eq : ∀ (u : List (Theory.Ev Nat (List Int))) (σ : StateM), SpecNorm sp σ →
    (specOf DS sp).run σ u = M.toSpec.run σ u
  | [], _, _ => rfl
  | (c, r) :: u, σ, hσ => by
      simp only [Theory.Spec.run]
      rw [← h.δ σ c r hσ, run_eq u _ (h.pres σ c r hσ)]

/-- From a normalized state, both specs present the same words along the same events. -/
theorem annot_eq : ∀ (u : List (Theory.Ev Nat (List Int))) (σ : StateM), SpecNorm sp σ →
    (specOf DS sp).annot σ u = M.toSpec.annot σ u
  | [], _, _ => rfl
  | (c, r) :: u, σ, hσ => by
      simp only [Theory.Spec.annot]
      rw [h.out σ c hσ, ← h.δ σ c r hσ, annot_eq u _ (h.pres σ c r hσ)]

/-- **A run that refines the certificate's spec through normalized states refines the model.** -/
theorem exec_refines {X : Theory.Exec StateM Nat (List Int)} (hX : X.Refines (specOf DS sp))
    (hn : ∀ n, X.R0 ≤ n → SpecNorm sp (X.arch n)) : X.Refines M.toSpec := by
  intro n hn0
  obtain ⟨hv, hr⟩ := hX n hn0
  exact ⟨(h.valid_iff _ _ (hn n hn0)).mp hv, by rw [hr, h.run_eq _ _ (hn n hn0)]⟩

/-- **The link holds for every table naming the same spec** (the same channels, input widths and
layout: a leaf map's table and the `.specfacts` table the link was checked on). -/
theorem same {sp' : RefMapSpec} (hs : SameSpec sp sp') : SpecLinkOK DS sp' M := by
  have hn := specNorm_same hs
  have he : specOf DS sp' = specOf DS sp := (specOf_same hs).symm
  refine ⟨fun σ c hσ => ?_, fun σ c hσ => ?_, fun σ c rs hσ => ?_, fun σ c rs hσ => ?_⟩
  · rw [he]; exact h.en σ c ((hn σ).mpr hσ)
  · rw [he]; exact h.out σ c ((hn σ).mpr hσ)
  · rw [he]; exact h.δ σ c rs ((hn σ).mpr hσ)
  · rw [he]; exact (hn _).mp (h.pres σ c rs ((hn σ).mpr hσ))

end SpecLinkOK

/-! ## The checks on the routes, and what an emitted verdict states -/

/-- The spec link check, the certificate specialized with fuel `sf`/`wf` (the fused route). -/
def runSpecLinkF (sf wf : Nat) (DS : DesignCert) (sp : RefMapSpec) (M : SpecModel)
    (pfF : List ByteArray) : Bool :=
  admitsWB DS &&
    match MemFused.projectMemFDesignAt sf wf DS with
    | .ok RS => runSpecLinkOf DS RS sp M pfF
    | .error _ => false

/-- The spec link check on route `r`. -/
def runSpecLinkOn (r : Sim) (DS : DesignCert) (sp : RefMapSpec) (M : SpecModel)
    (pfF : List ByteArray) : Bool :=
  admitsWB DS &&
    match r.stepper DS with
    | some RS => runSpecLinkOf DS RS sp M pfF
    | none => false

/-- Some proofs pass the spec link check (fp): the statement of `sym_refmap speclink ... emit:f1:`. -/
def SpecLinkChecked (sf wf : Nat) (DS : DesignCert) (sp : RefMapSpec) (M : SpecModel) : Prop :=
  ∃ pfF, runSpecLinkF sf wf DS sp M pfF = true

/-- Some proofs pass the spec link check on route `r`. -/
def SpecLinkCheckedOn (r : Sim) (DS : DesignCert) (sp : RefMapSpec) (M : SpecModel) : Prop :=
  ∃ pfF, runSpecLinkOn r DS sp M pfF = true

theorem SpecLinkChecked.ok {sf wf : Nat} {DS : DesignCert} {sp : RefMapSpec} {M : SpecModel}
    (h : SpecLinkChecked sf wf DS sp M) : SpecLinkOK DS sp M := by
  obtain ⟨pfF, h⟩ := h
  unfold runSpecLinkF at h
  simp only [Bool.and_eq_true] at h
  obtain ⟨hAS, hr⟩ := h
  split at hr
  · rename_i RS hS
    exact runSpecLinkOf_sound (MemResidual.of_projF hS) hAS hr
  · cases hr

theorem SpecLinkCheckedOn.ok {r : Sim} {DS : DesignCert} {sp : RefMapSpec} {M : SpecModel}
    (h : SpecLinkCheckedOn r DS sp M) : SpecLinkOK DS sp M := by
  obtain ⟨pfF, h⟩ := h
  unfold runSpecLinkOn at h
  simp only [Bool.and_eq_true] at h
  obtain ⟨hAS, hr⟩ := h
  split at hr
  · rename_i RS hS
    exact runSpecLinkOf_sound (Sim.stepper_sound hS) hAS hr
  · cases hr

#audit_axioms ME.sym_sound
#audit_axioms runSpecLinkOf_sound
#audit_axioms SpecLinkOK.valid_iff
#audit_axioms SpecLinkOK.run_eq
#audit_axioms SpecLinkOK.annot_eq
#audit_axioms SpecLinkOK.exec_refines
#audit_axioms SpecLinkOK.same
#audit_axioms SpecLinkChecked.ok
#audit_axioms SpecLinkCheckedOn.ok

end HDLProof.Check
