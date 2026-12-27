/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the meaning of an ISA description, the reference simulator

`IsaDesc.step d` is one step of the machine `d` describes, and `IsaDesc.run d n` at most `n` steps.
Both are plain executable functions, so they are the reference simulator of every description:
the test oracle of the engines generated from it (`IsaDesc.engine`, an `IsaEngine` with the
contract against `IsaDesc.ref`, `engine_sound`).

**The state** (`MState`) holds the pc, the named state elements and the register files' slots by
name, one byte memory per address space, the counters' counts, the exit code once the program has
ended, and the last step's record (what ran, the trap it took, its writes in order: `Event`).

**The reference interface** (`refIface d`) is the ISem+ interface (`PIface`) of the state:
- a register file is read and written through its index map: a slot, or a hard-wired value whose
  writes are dropped;
- a load or a store goes to the region of the memory map that holds all its bytes (`IsaDesc.region?`):
  RAM takes every access type; the exit device takes a write, which ends the program; a counter
  takes a read, which returns its count and adds one. Any other access fails, with the cause the
  control part names for its access type (`IsaDesc.faultCause`);
- a helper's body is evaluated on its arguments (with no helper calls: the check refuses them in a
  helper's body), and an effect's result and updates on its arguments, all reading the state before
  the effect.

**The step** (`IsaDesc.step`), the control part's skeleton:
1. the interrupt hooks, in order: the first whose condition holds makes its updates and takes a
   trap with its cause at the pc;
2. fetch: the first parcel at the pc (in the fetch space, from RAM), the length rule, the whole
   instruction (little-endian parcels); a failed fetch takes a trap with the fetch fault's cause;
3. decode: an illegal encoding, or no pattern, takes the illegal-instruction trap (value: the word);
   otherwise the matching pattern with the highest priority, the first of equals, gives the kind and
   its fields;
4. execute the kind's body (ISem+, `PStmt.exec`) from the state, the fall-through pc set to the pc
   plus the instruction's length;
5. commit (sequential): on retire (or wait) the pc becomes the pc the body set, or the fall-through
   pc; on a trap, trap entry: the control part's updates, then the pc becomes its vector. A trap
   at a pc (`trapAt`) enters with that pc and value 0.

Trap return is an effect the description names (`Control.ret`); the instructions that return call it.
-/
import LIFT.Desc.Parts
import LIFT.Engine

namespace LIFT.Desc

open LIFT.ISem (Ty)

/-! ## The state -/

/-- One write of a step, in order: the step's commit record. -/
inductive Event where
  | file (f : String) (idx : Nat) (v : Val)
  | scalar (n : String) (v : Val)
  | store (space : String) (addr n : Nat) (v : Val)
  | exit (code : Nat)
  deriving DecidableEq, Repr

/-- What a step did. -/
inductive Did where
  | start
  /-- an instruction of this kind and word ran -/
  | exec (kind : String) (word : Nat)
  /-- this interrupt hook was taken -/
  | irq (hook : String)
  | fetchFault
  /-- this word is illegal -/
  | illegal (word : Nat)
  deriving DecidableEq, Repr

/-- The state of a described machine. -/
structure MState where
  pc     : Nat
  /-- the fall-through pc of the instruction running -/
  npc    : Nat
  /-- the pc the instruction running set, if it set one -/
  next   : Option Nat
  scal   : String → Val
  /-- each register file's slots, by the file's name -/
  regs   : String → Nat → Val
  /-- each address space's bytes -/
  mem    : String → Nat → BitVec 8
  /-- each counter device's count, by the region's name -/
  ctr    : String → Nat
  /-- the exit code, once the program has written the exit device -/
  exit   : Option Nat
  /-- the last step: its pc, what it did, the trap it took (cause, value) and its writes -/
  lastPc : Nat
  did    : Did
  trap   : Option (String × Nat)
  log    : List Event

/-- `f` with the value at `k` replaced. -/
def upd {β : Type} (f : String → β) (k : String) (v : β) : String → β :=
  fun k' => if k' == k then v else f k'

def updR (f : String → Nat → Val) (k : String) (i : Nat) (v : Val) : String → Nat → Val :=
  fun k' i' => if k' == k && i' == i then v else f k' i'

/-! ## Memory and devices -/

/-- `n` bytes from `a`, little-endian. -/
def readLE (m : Nat → BitVec 8) (a : Nat) : Nat → Nat
  | 0 => 0
  | n + 1 => (m a).toNat + 256 * readLE m (a + 1) n

/-- Write the low `n` bytes of `v` from `a`, little-endian. -/
def writeLE (m : Nat → BitVec 8) (a v : Nat) : Nat → (Nat → BitVec 8)
  | 0 => m
  | n + 1 => writeLE (fun x => if x == a then BitVec.ofNat 8 v else m x) (a + 1) (v / 256) n

/-- The region of the memory map that holds the `n` bytes from `a` in `space`. -/
def IsaDesc.region? (d : IsaDesc) (space : String) (a n : Nat) : Option Region :=
  d.platform.regions.find? fun r => r.space == space && r.base ≤ a && a + n ≤ r.base + r.size

/-- The cause of a failed access of this type (the control part's; the illegal-instruction cause
when it names none). -/
def IsaDesc.faultCause (d : IsaDesc) (acc : Access) : String :=
  ((d.control.faults.find? (·.1 == acc)).map (·.2)).getD d.control.illegal

def IsaDesc.memLoad (d : IsaDesc) (s : MState) (sp : String) (acc : Access) (n a : Nat) :
    Except String Val × MState :=
  match d.region? sp a n with
  | some r =>
    match r.dev, acc with
    | .ram, _ => (.ok (.bv (8 * n) (BitVec.ofNat _ (readLE (s.mem sp) a n))), s)
    | .counter, .read =>
      (.ok (.bv (8 * n) (BitVec.ofNat _ (s.ctr r.name))), { s with ctr := upd s.ctr r.name (s.ctr r.name + 1) })
    | _, _ => (.error (d.faultCause acc), s)
  | none => (.error (d.faultCause acc), s)

def IsaDesc.memStore (d : IsaDesc) (s : MState) (sp : String) (acc : Access) (n a : Nat) (v : Val) :
    Option String × MState :=
  match d.region? sp a n with
  | some r =>
    match r.dev, acc with
    | .ram, .write | .ram, .rmw =>
      (none, { s with mem := upd s.mem sp (writeLE (s.mem sp) a v.toNat n), log := s.log ++ [.store sp a n v] })
    | .exit, .write => (none, { s with exit := some v.toNat, log := s.log ++ [.exit v.toNat] })
    | _, _ => (some (d.faultCause acc), s)
  | none => (some (d.faultCause acc), s)

/-! ## The reference interface -/

/-- A configuration entry's value. -/
def IsaDesc.paramVal (d : IsaDesc) (n : String) : Val :=
  match d.param? n with
  | some p => .bv p.width (BitVec.ofNat p.width p.value)
  | none => default

def IsaDesc.rdFile (d : IsaDesc) (s : MState) (f : String) (i : Val) : Val :=
  match d.file? f with
  | some rf =>
    match rf.map[i.toNat]? with
    | some (.slot k) => s.regs f k
    | some (.fixed v) => .bv rf.width (BitVec.ofNat rf.width v)
    | none => default
  | none => default

def IsaDesc.wrFile (d : IsaDesc) (s : MState) (f : String) (i v : Val) : MState :=
  match d.file? f with
  | some rf =>
    match rf.map[i.toNat]? with
    | some (.slot k) => { s with regs := updR s.regs f k v, log := s.log ++ [.file f i.toNat v] }
    | _ => s
  | none => s

/-- The interface without helpers and effects (what a helper's body is evaluated with). -/
def refBase (d : IsaDesc) : PIface String MState where
  pc s := .bv d.config.addrWidth (BitVec.ofNat _ s.pc)
  npc s := .bv d.config.addrWidth (BitVec.ofNat _ s.npc)
  setPc s v := { s with next := some v.toNat }
  param n := d.paramVal n
  rdS s n := s.scal n
  wrS s n v := { s with scal := upd s.scal n v, log := s.log ++ [.scalar n v] }
  rdR s f i := d.rdFile s f i
  wrR s f i v := d.wrFile s f i v
  load s sp acc n a := d.memLoad s sp acc n a.toNat
  store s sp acc n a v := d.memStore s sp acc n a.toNat v
  call _ _ _ := default
  eff s _ _ := (default, s)

/-- The interface with helpers (what an effect is evaluated with). -/
def refCall (d : IsaDesc) : PIface String MState :=
  { refBase d with
    call := fun s n args =>
      match d.fn? n with
      | some f => f.body.eval (refBase d) [] args s
      | none => default }

/-- One update, its expressions read from `s0` with the bound values `env`. -/
def Upd.apply {C σ : Type} (I : PIface C σ) (env : List Val) (s0 s : σ) : Upd → σ
  | .sreg n v => I.wrS s n (v.eval I [] env s0)
  | .reg f i v => I.wrR s f (i.eval I [] env s0) (v.eval I [] env s0)

/-- Updates in order, every expression read from `s0`. -/
def applyUpds {C σ : Type} (I : PIface C σ) (us : List Upd) (env : List Val) (s0 s : σ) : σ :=
  us.foldl (fun s u => u.apply I env s0 s) s

/-- **The reference interface** of a description. -/
def refIface (d : IsaDesc) : PIface String MState :=
  { refCall d with
    eff := fun s n args =>
      match d.eff? n with
      | some e => (e.result.eval (refCall d) [] args s, applyUpds (refCall d) e.upds args s s)
      | none => (default, s) }

/-! ## Fetch and decode -/

/-- `n` bytes from `a` in the fetch space, from RAM only. -/
def IsaDesc.fetchBytes (d : IsaDesc) (s : MState) (a n : Nat) : Option Nat :=
  match d.region? d.control.fetch a n with
  | some r => if r.dev == .ram then some (readLE (s.mem d.control.fetch) a n) else none
  | none => none

/-- The length rule: an instruction's length in parcels from its first parcel. -/
def Decode.lenOf (dc : Decode) (p0 : Nat) : Nat :=
  match dc.lenRules.find? (fun r => p0 &&& r.mask == r.bits) with
  | some r => r.parcels
  | none => dc.lenDefault

/-- The instruction at the pc: its word and its length in parcels, or `none` when a fetch fails. -/
def IsaDesc.fetch (d : IsaDesc) (s : MState) : Option (Nat × Nat) :=
  let pb := d.decode.parcel / 8
  match d.fetchBytes s s.pc pb with
  | none => none
  | some p0 =>
    let n := d.decode.lenOf p0
    (d.fetchBytes s s.pc (n * pb)).map (·, n)

def Pattern.matches (p : Pattern) (n w : Nat) : Bool := p.parcels == n && w &&& p.mask == p.bits

def Enc.matches (e : Enc) (n w : Nat) : Bool := e.parcels == n && w &&& e.mask == e.bits

/-- The pattern with the highest priority, the first of equals. -/
def best : List Pattern → Option Pattern
  | [] => none
  | p :: ps =>
    match best ps with
    | some q => if p.prio < q.prio then some q else some p
    | none => some p

/-- Decode a word of `n` parcels: `none` when it is illegal. -/
def Decode.decodeWord (dc : Decode) (n w : Nat) : Option Pattern :=
  if dc.illegal.any (·.matches n w) then none else best (dc.patterns.filter (·.matches n w))

/-- A field's width and value in a word. -/
def Field.widthVal (f : Field) (w : Nat) : Nat × Nat :=
  f.slices.foldl (fun (acc : Nat × Nat) (hl : Nat × Nat) =>
    let k := hl.1 + 1 - hl.2
    (acc.1 + k, acc.2 * 2 ^ k + (w / 2 ^ hl.2) % 2 ^ k)) (0, 0)

def Field.value (f : Field) (w : Nat) : Val :=
  let (k, v) := f.widthVal w
  .bv k (BitVec.ofNat k v)

/-- The fields' values in a word. -/
def Pattern.fieldVals (p : Pattern) (w : Nat) : List (String × Val) :=
  p.fields.map fun f => (f.name, f.value w)

/-! ## The step -/

/-- Trap entry: cause `c` with value `v`, taken at the pc `epc`. -/
def IsaDesc.trapEnter (d : IsaDesc) (c : String) (v : Val) (epc : Nat) (s : MState) : MState :=
  let I := refIface d
  let aw := d.config.addrWidth
  let code := ((d.cause? c).map (·.code)).getD 0
  let env : List Val := [.bv d.control.causeWidth (BitVec.ofNat _ code),
    .bv d.config.regWidth (v.asBv d.config.regWidth), .bv aw (BitVec.ofNat aw epc)]
  let s1 := applyUpds I d.control.entry env s s
  { s1 with pc := (d.control.vector.eval I [] env s).toNat % 2 ^ aw, trap := some (c, v.toNat) }

/-- Commit an instruction's outcome (the sequential rule). `w` is its word. -/
def IsaDesc.commit (d : IsaDesc) (w : Nat) (o : POutcome String) (s : MState) : MState :=
  match o with
  | .retire | .wait => { s with pc := (s.next.getD s.npc) % 2 ^ d.config.addrWidth }
  | .trap c v => d.trapEnter c v s.pc s
  | .trapAt c a => d.trapEnter c (.bv 0 0) (a.toNat % 2 ^ d.config.addrWidth) s
  | .illegal => d.trapEnter d.control.illegal (.bv d.config.regWidth (BitVec.ofNat _ w)) s.pc s

/-- Execute the instruction at the pc: fetch, decode, execute, commit. -/
def IsaDesc.execute (d : IsaDesc) (s : MState) : MState :=
  let aw := d.config.addrWidth
  match d.fetch s with
  | none => d.trapEnter (d.faultCause .fetch) (.bv aw (BitVec.ofNat aw s.pc)) s.pc { s with did := .fetchFault }
  | some (w, n) =>
    let s := { s with npc := (s.pc + n * (d.decode.parcel / 8)) % 2 ^ aw }
    let ill := d.trapEnter d.control.illegal (.bv d.config.regWidth (BitVec.ofNat _ w)) s.pc
      { s with did := .illegal w }
    match d.decode.decodeWord n w with
    | none => ill
    | some p =>
      match d.kind? p.kind with
      | none => ill
      | some k =>
        let s := { s with did := .exec k.name w }
        let r := k.body.exec (refIface d) s (p.fieldVals w) [] s
        d.commit w r.1 r.2

/-- **One step of the described machine.** -/
def IsaDesc.step (d : IsaDesc) (s0 : MState) : MState :=
  let s : MState := { s0 with next := none, log := [], trap := none, lastPc := s0.pc, did := .start }
  match d.control.hooks.find? (fun h => (h.cond.eval (refIface d) [] [] s).asBool) with
  | some h =>
    let s1 := applyUpds (refIface d) h.ack [] s s
    d.trapEnter h.cause (.bv 0 0) s.pc { s1 with did := .irq h.name }
  | none => d.execute s

/-! ## Reset, loading, runs -/

def Scalar.resetVal (sc : Scalar) : Val :=
  match sc.ty with
  | .bv w => .bv w (BitVec.ofNat w sc.reset)
  | .bool => .bool (sc.reset != 0)

/-- The state at reset: the platform's reset pc, every named state element at its reset value,
every register slot and every byte zero. -/
def IsaDesc.reset (d : IsaDesc) : MState where
  pc := d.platform.resetPc % 2 ^ d.config.addrWidth
  npc := 0
  next := none
  scal n := match d.scalar? n with
    | some sc => sc.resetVal
    | none => default
  regs f _ := match d.file? f with
    | some rf => .bv rf.width 0
    | none => default
  mem _ _ := 0
  ctr _ := 0
  exit := none
  lastPc := 0
  did := .start
  trap := none
  log := []

/-- A byte of a program image (zero outside its segments). -/
def imageByte (img : HDLProof.Run.Image) (a : Nat) : BitVec 8 :=
  match img.segments.toList.find? (fun g => g.addr ≤ a && a < g.addr + g.bytes.size) with
  | some g => BitVec.ofNat 8 (g.bytes.get! (a - g.addr)).toNat
  | none => 0

/-- The state at reset with a program image in the fetch space. The program starts at the
platform's reset pc. -/
def IsaDesc.load (d : IsaDesc) (img : HDLProof.Run.Image) : MState :=
  { d.reset with mem := fun sp a => if sp == d.control.fetch then imageByte img a else 0 }

/-- The program has ended (it wrote the exit device). -/
def MState.done (s : MState) : Bool := s.exit.isSome

/-- **At most `n` steps**, stopping when the program has ended (`LIFT.runByStep`). -/
def IsaDesc.run (d : IsaDesc) (n : Nat) (s : MState) : MState × Stop × Nat :=
  runByStep (fun s => some (d.step s)) MState.done n s

/-- The description as the reference of the engine interface (`LIFT/Engine.lean`). -/
def IsaDesc.ref (d : IsaDesc) : IsaRef MState where
  start img _ := d.load img
  step s := some (d.step s)
  done := MState.done

theorem IsaDesc.run_eq_runN (d : IsaDesc) (n : Nat) (s : MState) : d.run n s = d.ref.runN n s := rfl

/-! ## The commit log -/

/-- `n` in hexadecimal, at least `k` digits, with `0x`. -/
def hexStr (k n : Nat) : String :=
  let ds := Nat.toDigits 16 n
  "0x" ++ String.ofList (List.replicate (k - ds.length) '0' ++ ds)

def Val.render : Val → String
  | .bv w x => hexStr ((w + 3) / 4) x.toNat
  | .bool b => toString b

def Event.render : Event → String
  | .file f i v => s!"{f}[{i}]={v.render}"
  | .scalar n v => s!"{n}={v.render}"
  | .store sp a n v => s!"{sp}[{hexStr 1 a}]:{n}={v.render}"
  | .exit c => s!"exit={c}"

/-- The commit-log line of the step that ended in `s`: its pc, what it did, its writes in order,
and the trap it took. -/
def IsaDesc.commitLine (d : IsaDesc) (s : MState) : String :=
  let aw := (d.config.addrWidth + 3) / 4
  let what := match s.did with
    | .start => "start"
    | .exec k w => s!"{hexStr 1 w} {k}"
    | .irq h => s!"irq {h}"
    | .fetchFault => "fetch-fault"
    | .illegal w => s!"{hexStr 1 w} illegal"
  let ws := s.log.map (" " ++ ·.render)
  let tr := match s.trap with
    | some (c, v) => s!" trap {c} {hexStr 1 v}"
    | none => ""
  s!"{hexStr aw s.lastPc} {what}{String.join ws}{tr}"

/-- The line that ends a trace: why the run stopped, and the exit code. -/
def stopLine (s : MState) : Stop → String
  | .done => s!"stop done exit={s.exit.getD 0}"
  | .fuel => "stop fuel"
  | .unsupported => "stop unsupported"

/-- At most `n` steps, with each step's commit-log line: the lines, the state and why it stopped. -/
def IsaDesc.traceLoop (d : IsaDesc) : Nat → MState → List String × MState × Stop
  | 0, s => ([], s, .fuel)
  | n + 1, s =>
    if s.done then ([], s, .done)
    else
      let s' := d.step s
      let r := d.traceLoop n s'
      (d.commitLine s' :: r.1, r.2)

/-- **The reference simulator's trace**: one commit-log line per step, then the stop line. -/
def IsaDesc.trace (d : IsaDesc) (n : Nat) (s : MState) : List String :=
  let r := d.traceLoop n s
  r.1 ++ [stopLine r.2.1 r.2.2]

/-- The trace's run is the run: the same final state and stop reason. -/
theorem IsaDesc.traceLoop_run (d : IsaDesc) : ∀ (n : Nat) (s : MState),
    (d.traceLoop n s).2 = ((d.run n s).1, (d.run n s).2.1) := by
  intro n
  induction n with
  | zero => intro s; rfl
  | succ n ih =>
    intro s
    simp only [IsaDesc.traceLoop, IsaDesc.run, runByStep]
    split
    · rfl
    · exact ih _

/-- **The reference simulator as an engine** (`LIFT/Engine.lean`): its state is the reference's. -/
def IsaDesc.engine (d : IsaDesc) : IsaEngine MState MState :=
  IsaEngine.ofStep "ref" (fun img _ => d.load img) (fun s => some (d.step s)) MState.done id
    (fun _ s' => some (d.commitLine s'))

/-- The reference engine has the engine contract against the description, from every state. -/
theorem IsaDesc.engine_sound (d : IsaDesc) : d.engine.SoundWith d.ref (fun _ => True) :=
  IsaEngine.ofStep_sound _ _ _ _ _ _ d.ref _ (fun _ _ => rfl) (fun _ _ => ⟨fun _ _ => trivial, rfl⟩)
    (fun _ => rfl)

end LIFT.Desc
