/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT's commit level: one commit record per instruction (milestone M3c, instance B)

`RTL.lean` states LIFT's RTL theorem once for every spec. Instance A is a core's own bus-level spec
(written where the core is verified). This file is instance B's spec, the commit level: a core retires
one instruction at a time and reports it on an RVFI-style port (RISC-V Formal Interface). The spec is one
per profile, not per core: a second core of the same profile needs only its observation map (its RVFI
signals as the words below) and one refinement check.

The commit record covers RVFI's fields of one retirement: `rvfi_order` (the instruction's index),
`rvfi_pc_rdata`, `rvfi_insn`, `rvfi_mode`, `rvfi_ixl`, `rvfi_intr`, `rvfi_rs1_addr`/`rdata`,
`rvfi_rs2_addr`/`rdata`, `rvfi_mem_addr`/`rmask`/`wmask`/`wdata`/`rdata`, `rvfi_rd_addr`/`wdata`,
`rvfi_trap`, `rvfi_halt`, `rvfi_pc_wdata`, and the CSR fields (`rvfi_csr_<name>_rmask`/`wmask`/`rdata`/`wdata`)
of the `nc` CSRs a profile reports, in the profile's order (`nc = 0`: a profile that reports no CSR).

## The spec

- `Sem A il xl nb nc`: a profile's semantics at commit level, over its architectural state `A` (the pc,
  the registers, and whatever else the profile keeps), with `il`-bit instruction words, `xl`-bit
  registers and addresses, `nb` byte lanes per memory word and `nc` CSRs reported. For a state `a`: the pc of its next
  instruction (`pc`), its privilege mode and register width code (`mode`, `ixl`, RVFI's codes) and
  whether it is the first instruction of a trap handler (`intr`). For an instruction word `w` from `a`:
  the registers it reads with their values (`src`), the memory access it makes (`acc`, all zero when
  none), and, given the word its load read (`d`), its retirement (`ret`: the register written, the
  value, whether it traps, the next pc), its CSR reports (`csr`: one `Csr` per CSR the profile reports,
  RVFI's read and write masks and data, each in 64 bits) and the next state (`next`). A trap halts: the spec stops in
  `halted` (so no instruction is ever the first of a trap handler, and `rvfi_halt` is the trap).
- `spec P ow`: the channel spec (`HDLProof.Theory.Spec`). Its state is a commit state `St` and the
  number of instructions retired so far, modulo `2 ^ ow` (RVFI's `order`, 64 bits in RVFI). It has
  ONE channel. Each instruction is three events on it, in order:
  - **fetch** presents the pc, the order, the mode, the ixl and intr, and takes the instruction word
    (as the core fetched it);
  - **mem** presents the access (word address, read mask, write mask, the written bytes in their
    lanes, 0 elsewhere) and the registers read (rs1, its value, rs2, its value), and takes the word
    the load read (0 for no load);
  - **wb** presents the retirement (rd, the value written, trap, the next pc, halt) and the CSR
    reports, and takes 0; it counts the instruction.
  The instruction word and the load data are inputs: the spec keeps no memory. They are one
  channel's responses because an environment answers each channel from that channel's own history
  (`Theory.Env`): the memory's answer to a fetch or a load depends on the earlier stores, which are
  on this channel. Every output is a function of the state (the spec is Moore), and one channel is
  confluent alone, so `sym_refmap specfacts` holds for the spec's certificate.
- `St`: the phase, the architectural state, and the word and load data taken so far in the current
  instruction (0 between instructions: the wb event clears them).
- `Rec`: one commit record (what the fetch presents, the word, the access and the registers read,
  the load data, the retirement, the CSR reports); `Rec.events` its three events.

## The model's side, once per profile and reference

- `View`: how a reference's run is seen at commit level: the commit state of each reference state,
  and, for each step, the instruction it retires (its word and its load data) or none (an internal
  step, e.g. a reset fetch).
- `View.cref`: the reference with a count of the instructions its steps retired (the order), so that a
  profile's view need not count; `View.map` maps the counting reference's runs into `spec P ow`.
  `View.cref_trace`: a record that does not read the count is the reference's own.
- `View.refines`: the counting reference's run refines `spec P ow`, from one obligation per step of the
  reference (the architectural state after the step is `P.next`'s, or the halted state after a trap).
- `View.annot`, `View.stream`: under the same obligations the run's stream is the counting reference's
  own record of commit records (`IsaRef.trace` of `View.recs`).

## The words a certificate presents

`Obs.ints`: the standard layout of an event's observed words, `9 + 4 * nc` words
`[tag, w1, ..., w8, c1, ..., c(4nc)]`:

| event | tag | w1 | w2 | w3 | w4 | w5 | w6 | w7 | w8 | c1 .. c(4nc) |
|---|---|---|---|---|---|---|---|---|---|---|
| fetch | 0 | pc | 0 | 0 | 0 | order | mode | ixl | intr | 0 |
| mem | 1 | addr | rmask | wmask | wdata | rs1 | rs1 value | rs2 | rs2 value | 0 |
| wb | 2 | rd | value | trap | pc_next | halt | 0 | 0 | 0 | each CSR's rmask, wmask, rdata, wdata |

(w1..w4 are the words of the record without the RVFI fields added since; w5..w8 carry those; the CSR
words follow, four per CSR, in the profile's order. With `nc = 0` the layout is the nine words alone.)

The commit spec's certificate presents these outputs; a core's observation map reads its RVFI port
into the same words. `Obs.ofInts` reads them back (`ofInts_ints`, the CSR words four at a time).

## The memory hypothesis

`MemIf`: what a fetch and a load read from a memory and what a store writes. `envMem`: the
environment that answers each fetch and load from the memory after the earlier stores. With
`prefetch` set, a fetch reads the memory before the previous instruction's store, as a core that
fetches the next word before an instruction's data access does. `envInts` is the same on
the certificate's words.

## Through a certificate of the spec (`hP` and `hEP` of `fast_rtl_streams`)

Given a one-to-one refinement of `spec P ow` by a certificate's channel spec (`SpecRefines` with
`OneToOne`, words `Obs.ints`, responses `rsInts`), proved once per profile: `View.refinesC` (the
counting reference's run refines the certificate: `hP`), `View.streamC` (its stream is the records'
words, `recInts`), `View.obeysC` (it obeys the memory on the certificate's words: `hEP`).

Mathlib-free, no ISA.
-/
import LIFT.RTL

namespace LIFT.Commit

open HDLProof

/-! ## The commit record -/

/-- Where the spec is within an instruction's three events, or halted after a trap. -/
inductive Phase where
  | fetch | mem | wb | halt
  deriving DecidableEq, Repr

/-- An instruction's memory access as an aligned word access: the word address, which bytes are
read and written, and the written bytes in their lanes (0 in the others). All zero: no access. -/
structure Acc (xl nb : Nat) where
  addr  : BitVec xl
  rmask : BitVec nb
  wmask : BitVec nb
  wdata : BitVec xl
  deriving DecidableEq, Repr

/-- No access. -/
def Acc.none {xl nb : Nat} : Acc xl nb := ⟨0, 0, 0, 0⟩

/-- The registers an instruction reads (RVFI's `rs1_addr`, `rs1_rdata`, `rs2_addr`, `rs2_rdata`): their
numbers and the values read, 0 and 0 for a register it does not read. -/
structure Src (xl : Nat) where
  rs1  : BitVec 5
  rs1v : BitVec xl
  rs2  : BitVec 5
  rs2v : BitVec xl
  deriving DecidableEq, Repr

/-- No register read. -/
def Src.none {xl : Nat} : Src xl := ⟨0, 0, 0, 0⟩

/-- What the fetch event presents (RVFI's `pc_rdata`, `order`, `mode`, `ixl`, `intr`): the pc, the
instruction's index in the run, the privilege mode, the register width code and whether it is the first
instruction of a trap handler. -/
structure Fetch (xl ow : Nat) where
  pc    : BitVec xl
  order : BitVec ow
  mode  : BitVec 2
  ixl   : BitVec 2
  intr  : Bool
  deriving DecidableEq, Repr

/-- An instruction's retirement: the register written (0 for none), its value (0 when rd is 0),
whether it traps, and the next pc. -/
structure Ret (xl : Nat) where
  rd     : BitVec 5
  value  : BitVec xl
  trap   : Bool
  pcNext : BitVec xl
  deriving DecidableEq, Repr

/-- One CSR's report on RVFI (`rvfi_csr_<name>_rmask`, `_wmask`, `_rdata`, `_wdata`): which bits the
instruction read and wrote, the value read (before the instruction) and the value written (after it),
each in 64 bits (RVFI's counter CSRs have 64 bits on RV32 too; a narrower CSR is zero-extended). -/
structure Csr where
  rmask : BitVec 64
  wmask : BitVec 64
  rdata : BitVec 64
  wdata : BitVec 64
  deriving DecidableEq, Repr

/-- No access to the CSR. -/
def Csr.none : Csr := ⟨0, 0, 0, 0⟩

/-- **A profile's semantics at commit level**, over the architectural state `A`, reporting `nc` CSRs. -/
structure Sem (A : Type) (il xl nb nc : Nat) where
  /-- the pc of the next instruction -/
  pc     : A → BitVec xl
  /-- the privilege mode it runs in (RVFI's `mode`: 3 for Machine) -/
  mode   : A → BitVec 2
  /-- the register width code (RVFI's `ixl`: 1 for 32 bits, 2 for 64) -/
  ixl    : A → BitVec 2
  /-- whether it is the first instruction of a trap handler (RVFI's `intr`) -/
  intr   : A → Bool
  /-- the registers the instruction `w` reads, with their values -/
  src    : A → BitVec il → Src xl
  /-- the access the instruction `w` makes -/
  acc    : A → BitVec il → Acc xl nb
  /-- its retirement, given the word its load read -/
  ret    : A → BitVec il → BitVec xl → Ret xl
  /-- its CSR reports, given the word its load read: one per CSR the profile reports, in its order -/
  csr    : A → BitVec il → BitVec xl → Vector Csr nc
  /-- the state after it (when it does not trap) -/
  next   : A → BitVec il → BitVec xl → A
  /-- the state after a trap -/
  halted : A

/-- The commit spec's state, without the order. -/
structure St (A : Type) (il xl : Nat) where
  ph   : Phase
  a    : A
  insn : BitVec il
  ld   : BitVec xl

/-- What an event presents. -/
inductive Obs (xl nb ow nc : Nat) where
  | fetch (f : Fetch xl ow)
  | mem (acc : Acc xl nb) (src : Src xl)
  | wb (ret : Ret xl) (csr : Vector Csr nc)
  /-- what the halted spec presents (never on an allowed event) -/
  | idle
  deriving DecidableEq, Repr

variable {A : Type} {il xl nb ow nc : Nat}

/-- The state after an instruction's wb event: halted after a trap, else at the next fetch with
the next architectural state. The word and the load data are cleared. -/
def Sem.after (P : Sem A il xl nb nc) (a : A) (w : BitVec il) (d : BitVec xl) : St A il xl :=
  if (P.ret a w d).trap then ⟨.halt, P.halted, 0, 0⟩ else ⟨.fetch, P.next a w d, 0, 0⟩

/-- What the fetch event of the instruction at `a`, the `o`-th, presents. -/
def Sem.fetchOf (P : Sem A il xl nb nc) (a : A) (o : BitVec ow) : Fetch xl ow :=
  ⟨P.pc a, o, P.mode a, P.ixl a, P.intr a⟩

/-- **The commit spec of a profile**: one channel; fetch, mem and wb events in turn; halted after a
trap. The state's second part counts the instructions retired, modulo `2 ^ ow`. -/
def spec (P : Sem A il xl nb nc) (ow : Nat) :
    Theory.Spec (St A il xl × BitVec ow) Unit (Obs xl nb ow nc) (BitVec xl) where
  en p _ := p.1.ph != .halt
  out p _ := match p.1.ph with
    | .fetch => .fetch (P.fetchOf p.1.a p.2)
    | .mem => .mem (P.acc p.1.a p.1.insn) (P.src p.1.a p.1.insn)
    | .wb => .wb (P.ret p.1.a p.1.insn p.1.ld) (P.csr p.1.a p.1.insn p.1.ld)
    | .halt => .idle
  δ p _ r := match p.1.ph with
    | .fetch => ({ p.1 with ph := .mem, insn := r.setWidth il }, p.2)
    | .mem => ({ p.1 with ph := .wb, ld := r }, p.2)
    | .wb => (P.after p.1.a p.1.insn p.1.ld, p.2 + 1)
    | .halt => p

/-- One commit record: what the fetch presents (the pc and the order among them), the instruction's
word, its access and the registers it read, the word its load read, its retirement and its CSR
reports. -/
structure Rec (il xl nb ow nc : Nat) where
  fetch : Fetch xl ow
  insn  : BitVec il
  acc   : Acc xl nb
  src   : Src xl
  ld    : BitVec xl
  ret   : Ret xl
  csr   : Vector Csr nc
  deriving DecidableEq, Repr

/-- The record's pc. -/
abbrev Rec.pc (c : Rec il xl nb ow nc) : BitVec xl := c.fetch.pc

/-- A record's three events, each with what it presents and what it takes. -/
def Rec.events (c : Rec il xl nb ow nc) : List (Unit × (Obs xl nb ow nc × BitVec xl)) :=
  [((), (.fetch c.fetch, c.insn.setWidth xl)), ((), (.mem c.acc c.src, c.ld)), ((), (.wb c.ret c.csr, 0))]

/-- The record of the `o`-th instruction, the word `w` with load data `d`, from `a`. -/
def Sem.record (P : Sem A il xl nb nc) (a : A) (o : BitVec ow) (w : BitVec il) (d : BitVec xl) :
    Rec il xl nb ow nc :=
  ⟨P.fetchOf a o, w, P.acc a w, P.src a w, d, P.ret a w d, P.csr a w d⟩

/-- The events of one instruction. -/
def insnEvs (w : BitVec il) (d : BitVec xl) : List (Theory.Ev Unit (BitVec xl)) :=
  [((), w.setWidth xl), ((), d), ((), 0)]

theorem setWidth_setWidth_le (h : il ≤ xl) (w : BitVec il) : (w.setWidth xl).setWidth il = w := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.getLsbD_setWidth]
  have : i < xl := by omega
  simp [hi, this]

/-- **One instruction from a fetch state**: its three events are allowed, end in `P.after` with the
order counted, and present its record. -/
theorem insn_step (P : Sem A il xl nb nc) (h32 : il ≤ xl) (a : A) (i0 : BitVec il) (l0 : BitVec xl)
    (o : BitVec ow) (w : BitVec il) (d : BitVec xl) :
    (spec P ow).Valid (⟨.fetch, a, i0, l0⟩, o) (insnEvs w d)
      ∧ (spec P ow).run (⟨.fetch, a, i0, l0⟩, o) (insnEvs w d) = (P.after a w d, o + 1)
      ∧ (spec P ow).annot (⟨.fetch, a, i0, l0⟩, o) (insnEvs w d) = (P.record a o w d).events := by
  refine ⟨⟨rfl, rfl, rfl, trivial⟩, ?_, ?_⟩
  · simp only [insnEvs, Theory.Spec.run, spec, setWidth_setWidth_le h32]
  · simp only [insnEvs, Theory.Spec.annot, spec, Sem.record, Rec.events, setWidth_setWidth_le h32]

/-! ## A reference's run at commit level -/

/-- **How a reference's run is seen at commit level**: the commit state of each reference state,
and the instruction the step from it retires (its word, as fetched, and its load data), or none
for a step that retires no instruction. The order is not the view's: `View.cref` counts. -/
structure View (Ref A : Type) (il xl : Nat) where
  st  : Ref → St A il xl
  ins : Ref → Option (BitVec il × BitVec xl)

variable {Ref : Type}

/-- The events of the step from `r`. -/
def View.evs (V : View Ref A il xl) (r : Ref) : List (Theory.Ev Unit (BitVec xl)) :=
  match V.ins r with
  | some (w, d) => insnEvs w d
  | none => []

/-- The count after the step from `r`: one more when the step retires an instruction. -/
def View.count (V : View Ref A il xl) (r : Ref) (k : BitVec ow) : BitVec ow :=
  if (V.ins r).isSome then k + 1 else k

/-- **The counting reference**: `R` with the number of instructions its steps retired so far, modulo
`2 ^ ow` (RVFI's `order`), started at 0. -/
def View.cref (V : View Ref A il xl) (R : IsaRef Ref) (ow : Nat) : IsaRef (Ref × BitVec ow) where
  start img t := (R.start img t, 0)
  step p := (R.step p.1).map fun r' => (r', V.count p.1 p.2)
  done p := R.done p.1

/-- The view as a map of the counting reference's runs into the commit spec. -/
def View.map (V : View Ref A il xl) (ow : Nat) : EventMap (Ref × BitVec ow) (St A il xl × BitVec ow) Unit (BitVec xl) :=
  ⟨fun p => (V.st p.1, p.2), fun p => V.evs p.1⟩

/-- The commit records of the step from `p`: one, or none. -/
def View.recs (P : Sem A il xl nb nc) (V : View Ref A il xl) (p : Ref × BitVec ow) : List (Rec il xl nb ow nc) :=
  match V.ins p.1 with
  | some (w, d) => [P.record (V.st p.1).a p.2 w d]
  | none => []

/-- **The obligation of one step**: a step that retires an instruction starts at a fetch and ends
in `P.after`; a step that retires none leaves the commit state. -/
def View.StepOK (P : Sem A il xl nb nc) (V : View Ref A il xl) (r r' : Ref) : Prop :=
  match V.ins r with
  | some (w, d) => (V.st r).ph = .fetch ∧ V.st r' = P.after (V.st r).a w d
  | none => V.st r' = V.st r

/-- The counting reference's run, read without the count, is the reference's: its states. -/
theorem View.cref_runN (V : View Ref A il xl) (R : IsaRef Ref) (ow : Nat) :
    ∀ (n : Nat) (p : Ref × BitVec ow),
      ((V.cref R ow).runN n p).1.1 = (R.runN n p.1).1 ∧ ((V.cref R ow).runN n p).2 = (R.runN n p.1).2
  | 0, _ => ⟨rfl, rfl⟩
  | n + 1, p => by
    simp only [IsaRef.runN, runByStep, View.cref]
    by_cases hd : R.done p.1 = true
    · simp [hd]
    · simp only [hd, Bool.false_eq_true, ↓reduceIte]
      cases hs : R.step p.1 with
      | none => simp
      | some r' =>
        simp only [Option.map_some]
        exact View.cref_runN V R ow n (r', V.count p.1 p.2)

/-- **A record that does not read the count is the reference's own.** -/
theorem View.cref_trace {α : Type} (V : View Ref A il xl) (R : IsaRef Ref) (ow : Nat) (f : Ref → List α) :
    ∀ (n : Nat) (p : Ref × BitVec ow), (V.cref R ow).trace (fun q => f q.1) p n = R.trace f p.1 n
  | 0, _ => rfl
  | n + 1, p => by
    simp only [IsaRef.trace, View.cref_trace V R ow f n p, (View.cref_runN V R ow (n + 1) p).2,
      (View.cref_runN V R ow n p).1]

/-- **Records read without their order are the reference's own record**: for a function of a record
that does not read its order, the counting reference's record is the reference's record of each step's
records with order 0. -/
theorem View.cref_trace_recs {nb : Nat} {β : Type} (P : Sem A il xl nb nc) (V : View Ref A il xl) (R : IsaRef Ref)
    (ow : Nat) (g : Rec il xl nb ow nc → β)
    (hg : ∀ (c : Rec il xl nb ow nc) (o : BitVec ow), g { c with fetch := { c.fetch with order := o } } = g c)
    (r0 : Ref) (k0 : BitVec ow) (n : Nat) :
    ((V.cref R ow).trace (V.recs P) (r0, k0) n).map g = R.trace (fun r => (V.recs P (r, 0)).map g) r0 n := by
  rw [← IsaRef.trace_map]
  have e : (fun p : Ref × BitVec ow => (V.recs P p).map g) = fun p => (V.recs P (p.1, 0)).map g := by
    funext p
    obtain ⟨r, k⟩ := p
    simp only [View.recs]
    split
    · simp only [List.map_cons, List.map_nil, List.cons.injEq, and_true]
      exact hg (P.record (V.st r).a 0 _ _) k
    · rfl
  rw [e]
  exact V.cref_trace R ow (fun r => (V.recs P (r, 0)).map g) n (r0, k0)

/-- **The counting reference's engine**: the reference, step by step, with the count. -/
def View.cengine (V : View Ref A il xl) (R : IsaRef Ref) (ow : Nat) (name : String) :
    IsaEngine (Ref × BitVec ow) (Ref × BitVec ow) :=
  IsaEngine.ofStep name (V.cref R ow).start (V.cref R ow).step (V.cref R ow).done id (fun _ _ => none)

/-- The counting reference's engine has the contract, with no invariant. -/
theorem View.cengine_sound (V : View Ref A il xl) (R : IsaRef Ref) (ow : Nat) (name : String) :
    (V.cengine R ow name).SoundWith (V.cref R ow) (fun _ => True) :=
  IsaEngine.ofStep_sound _ _ _ _ _ _ (V.cref R ow) _ (fun _ _ => rfl)
    (fun s _ => ⟨fun _ _ => trivial, by simp⟩) (fun _ => rfl)

theorem View.step_of (P : Sem A il xl nb nc) (h32 : il ≤ xl) (V : View Ref A il xl) {r r' : Ref}
    (k : BitVec ow) (h : V.StepOK P r r') :
    (spec P ow).Valid ((V.map ow).st (r, k)) ((V.map ow).evs (r, k))
      ∧ (V.map ow).st (r', V.count r k) = (spec P ow).run ((V.map ow).st (r, k)) ((V.map ow).evs (r, k))
      ∧ (spec P ow).annot ((V.map ow).st (r, k)) ((V.map ow).evs (r, k))
        = ((V.recs P (r, k)).map Rec.events).flatten := by
  unfold View.StepOK at h
  simp only [View.map, View.evs, View.recs, View.count]
  split at h
  · rename_i w d hins
    obtain ⟨hph, hs⟩ := h
    have e : V.st r = ⟨.fetch, (V.st r).a, (V.st r).insn, (V.st r).ld⟩ := by
      cases hst : V.st r; simp_all
    obtain ⟨hv, hr, ha⟩ := insn_step P h32 (V.st r).a (V.st r).insn (V.st r).ld k w d
    simp only [hins, Option.isSome_some, ↓reduceIte]
    rw [e]
    refine ⟨hv, ?_, ?_⟩
    · rw [hr, hs]
    · simp only [ha, List.map_cons, List.map_nil, List.flatten_cons, List.flatten_nil, List.append_nil]
  · rename_i hins
    simp only [hins, Option.isSome_none, Bool.false_eq_true, ↓reduceIte]
    exact ⟨trivial, by rw [h]; rfl, rfl⟩

/-- One step of the counting reference from one of the reference. -/
theorem View.cref_step (V : View Ref A il xl) (R : IsaRef Ref) {p p' : Ref × BitVec ow}
    (hs : (V.cref R ow).step p = some p') : R.step p.1 = some p'.1 ∧ p'.2 = V.count p.1 p.2 := by
  simp only [View.cref] at hs
  cases h : R.step p.1 with
  | none => rw [h] at hs; cases hs
  | some r' =>
    rw [h] at hs
    simp only [Option.map_some, Option.some.injEq] at hs
    subst hs
    exact ⟨rfl, rfl⟩

/-- **The counting reference's run refines the commit spec** (`hP` of `fast_rtl_streams`, before the
certificate), from one obligation per step of the reference taken from a state with `I`. -/
theorem View.refines (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (k0 : BitVec ow) : ((V.cref R ow).exec (V.map ow) (r0, k0)).Refines (spec P ow) :=
  (V.cref R ow).exec_refines (V.map ow) (fun p => I p.1) (fun p hI hd p' hs => by
    obtain ⟨hs1, hs2⟩ := V.cref_step R hs
    obtain ⟨hI', hok⟩ := hstep p.1 hI hd p'.1 hs1
    obtain ⟨hv, hr, _⟩ := V.step_of P h32 p.2 hok
    refine ⟨hI', hv, ?_⟩
    have e : p' = (p'.1, V.count p.1 p.2) := by rw [← hs2]
    rw [e]; exact hr) h0

/-- **The run's events are the counting reference's commit records**: under `View.refines`'s
obligations, the run's events so far, each with what it presents, are the events of the records of
the steps so far. -/
theorem View.annot (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (k0 : BitVec ow) (n : Nat) :
    (spec P ow).annot (((V.cref R ow).exec (V.map ow) (r0, k0)).arch ((V.cref R ow).exec (V.map ow) (r0, k0)).R0)
        (((V.cref R ow).exec (V.map ow) (r0, k0)).upTo n)
      = (((V.cref R ow).trace (V.recs P) (r0, k0) n).map Rec.events).flatten := by
  rw [← (V.cref R ow).trace_map (V.recs P) Rec.events (r0, k0) n]
  rw [show (((V.cref R ow).trace (fun s => (V.recs P s).map Rec.events) (r0, k0) n).flatten)
      = (V.cref R ow).trace (fun s => ((V.recs P s).map Rec.events).flatten) (r0, k0) n from
      (trace_flatten (V.cref R ow) _ (r0, k0) n).symm]
  exact (V.cref R ow).exec_annot (V.map ow) (fun p => I p.1) (fun s => ((V.recs P s).map Rec.events).flatten)
    (fun p hI hd p' hs => by
      obtain ⟨hs1, hs2⟩ := V.cref_step R hs
      obtain ⟨hI', hok⟩ := hstep p.1 hI hd p'.1 hs1
      obtain ⟨hv, hr, ha⟩ := V.step_of P h32 p.2 hok
      have e : p' = (p'.1, V.count p.1 p.2) := by rw [← hs2]
      refine ⟨hI', hv, ?_, ha⟩
      rw [e]; exact hr) h0 n
where
  trace_flatten {Q β : Type} (R : IsaRef Q) (f : Q → List (List β)) (r : Q) :
      ∀ n, R.trace (fun s => (f s).flatten) r n = (R.trace f r n).flatten
    | 0 => rfl
    | n + 1 => by
      simp only [IsaRef.trace, List.flatten_append, trace_flatten R f r n]
      split <;> simp

/-- **The run's stream is the counting reference's commit records**: the run's one stream, as a run of
the commit spec, is the events of the records of the steps so far. -/
theorem View.stream (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (k0 : BitVec ow) (n : Nat) :
    ((V.cref R ow).exec (V.map ow) (r0, k0)).stream (spec P ow) () n
      = (((V.cref R ow).trace (V.recs P) (r0, k0) n).map Rec.events).flatten.map (·.2) := by
  unfold Theory.Exec.stream
  rw [Theory.Spec.chan_eq_annot, View.annot P h32 R V I hstep h0 k0 n]
  simp only [Theory.Spec.chanOf]
  generalize (((V.cref R ow).trace (V.recs P) (r0, k0) n).map Rec.events).flatten = l
  induction l with
  | nil => rfl
  | cons e l ih => simp

/-! ## The certificate's words -/

/-- A CSR report's four words: read mask, write mask, value read, value written. -/
def Csr.ints (c : Csr) : List Int := [c.rmask.toNat, c.wmask.toNat, c.rdata.toNat, c.wdata.toNat]

/-- The CSR reports' words, four per CSR, in order. -/
def csrInts (c : Vector Csr nc) : List Int := c.toList.flatMap Csr.ints

/-- A CSR report read back from its four words (the first four of `l`). -/
def Csr.ofInts (l : List Int) : Csr :=
  ⟨BitVec.ofInt 64 (l.getD 0 0), BitVec.ofInt 64 (l.getD 1 0), BitVec.ofInt 64 (l.getD 2 0),
    BitVec.ofInt 64 (l.getD 3 0)⟩

/-- An event's observed words, in the commit spec certificate's layout `[tag, w1, ..., w8]` and then
four words per CSR (the wb event's CSR reports; 0 in every other event). -/
def Obs.ints : Obs xl nb ow nc → List Int
  | .fetch f => ([0, f.pc.toNat, 0, 0, 0, f.order.toNat, f.mode.toNat, f.ixl.toNat, (f.intr.toNat : Int)] : List Int)
      ++ List.replicate (4 * nc) 0
  | .mem a s => ([1, a.addr.toNat, a.rmask.toNat, a.wmask.toNat, a.wdata.toNat, s.rs1.toNat, s.rs1v.toNat,
      s.rs2.toNat, s.rs2v.toNat] : List Int) ++ List.replicate (4 * nc) 0
  | .wb r c => ([2, r.rd.toNat, r.value.toNat, (r.trap.toNat : Int), r.pcNext.toNat, (r.trap.toNat : Int), 0, 0, 0] :
      List Int) ++ csrInts c
  | .idle => ([3, 0, 0, 0, 0, 0, 0, 0, 0] : List Int) ++ List.replicate (4 * nc) 0

/-- The observed words read back (a wb event's halt word is its trap word; its CSR reports are the
words from the tenth on, four each). -/
def Obs.ofInts (l : List Int) : Obs xl nb ow nc :=
  let w (k : Nat) : Int := l.getD k 0
  if w 0 = 0 then .fetch ⟨BitVec.ofInt xl (w 1), BitVec.ofInt ow (w 5), BitVec.ofInt 2 (w 6), BitVec.ofInt 2 (w 7),
    w 8 != 0⟩
  else if w 0 = 1 then .mem ⟨BitVec.ofInt xl (w 1), BitVec.ofInt nb (w 2), BitVec.ofInt nb (w 3),
    BitVec.ofInt xl (w 4)⟩ ⟨BitVec.ofInt 5 (w 5), BitVec.ofInt xl (w 6), BitVec.ofInt 5 (w 7), BitVec.ofInt xl (w 8)⟩
  else if w 0 = 2 then .wb ⟨BitVec.ofInt 5 (w 1), BitVec.ofInt xl (w 2), w 3 != 0, BitVec.ofInt xl (w 4)⟩
    (Vector.ofFn fun i => Csr.ofInts (l.drop (9 + 4 * i.val)))
  else .idle

theorem ofInt_toNat {w : Nat} (x : BitVec w) : BitVec.ofInt w (x.toNat : Int) = x := by
  rw [BitVec.ofInt_natCast, BitVec.ofNat_toNat, BitVec.setWidth_eq]

theorem Csr.ofInts_ints (c : Csr) (l : List Int) : Csr.ofInts (c.ints ++ l) = c := by
  obtain ⟨a, b, d, e⟩ := c
  simp [Csr.ofInts, Csr.ints]

theorem Csr.length_ints (c : Csr) : c.ints.length = 4 := rfl

/-- The words of the CSR reports from the `i`-th on. -/
theorem flatMap_ints_drop : ∀ (l : List Csr) (i : Nat) (h : i < l.length),
    (l.flatMap Csr.ints).drop (4 * i) = l[i].ints ++ (l.drop (i + 1)).flatMap Csr.ints
  | [], _, h => absurd h (Nat.not_lt_zero _)
  | c :: l, 0, _ => by simp
  | c :: l, i + 1, h => by
    rw [List.flatMap_cons, show 4 * (i + 1) = 4 + 4 * i by omega, ← List.drop_drop,
      List.drop_left' (Csr.length_ints c)]
    exact flatMap_ints_drop l i (by simpa using h)

theorem csrs_ofInts (l9 : List Int) (hl : l9.length = 9) (c : Vector Csr nc) :
    (Vector.ofFn fun i : Fin nc => Csr.ofInts ((l9 ++ csrInts c).drop (9 + 4 * i.val))) = c := by
  apply Vector.ext
  intro i hi
  rw [Vector.getElem_ofFn, List.drop_append, hl,
    List.drop_eq_nil_of_le (by rw [hl]; omega), List.nil_append, show 9 + 4 * i - 9 = 4 * i by omega,
    csrInts, flatMap_ints_drop c.toList i (by simpa using hi), Csr.ofInts_ints]
  simp

theorem ofInts_ints (o : Obs xl nb ow nc) (h : o ≠ .idle) : Obs.ofInts (o.ints) = o := by
  cases o with
  | fetch f =>
    obtain ⟨pc, od, md, ix, it⟩ := f
    cases it <;> simp [Obs.ints, Obs.ofInts]
  | mem a s => simp [Obs.ints, Obs.ofInts]
  | wb r c =>
    obtain ⟨rd, v, t, p⟩ := r
    have hc := csrs_ofInts ([2, (rd.toNat : Int), v.toNat, (t.toNat : Int), p.toNat, (t.toNat : Int), 0, 0, 0] : List Int)
      rfl c
    cases t <;> simp only [Obs.ints, Obs.ofInts, hc] <;> simp
  | idle => exact absurd rfl h

/-- A response word as the certificate's response words. -/
def rsInts (r : BitVec xl) : List Int := [(r.toNat : Int)]

/-- An annotated event as the certificate's channel 0 event. -/
def evInts (e : Unit × (Obs xl nb ow nc × BitVec xl)) : Nat × (List Int × List Int) :=
  (0, (e.2.1.ints, rsInts e.2.2))
/-! ## The memory hypothesis -/

/-- What a fetch and a load read from a memory, what a store writes, and whether a fetch reads
the memory before the previous instruction's store (a core that fetches the next word before an
instruction's data access). -/
structure MemIf (M : Type) (xl nb : Nat) where
  fetch    : M → BitVec xl → BitVec xl
  load     : M → Acc xl nb → BitVec xl
  store    : M → Acc xl nb → M
  prefetch : Bool

/-- The memories after a list of events: the memory before the last access's store, and the
memory after all stores. -/
def MemIf.after {M : Type} (I : MemIf M xl nb) : M × M → List (Obs xl nb ow nc) → M × M
  | p, [] => p
  | (_, m), .mem a _ :: h => I.after (m, I.store m a) h
  | p, _ :: h => I.after p h

/-- The answer to the last of the requests `h` (oldest first), from the memories `p`: a fetch reads
its word, a load its word, anything else 0. -/
def MemIf.answer {M : Type} (I : MemIf M xl nb) (p : M × M) (h : List (Obs xl nb ow nc)) : BitVec xl :=
  let q := I.after p h.dropLast
  match h.getLast? with
  | some (.fetch f) => I.fetch (if I.prefetch then q.1 else q.2) f.pc
  | some (.mem a _) => if a.rmask = 0 then 0 else I.load q.2 a
  | _ => 0

/-- **The memory as an environment**: each fetch and load is answered from the memory `m0` after
the earlier stores. -/
def envMem {M : Type} (I : MemIf M xl nb) (m0 : M) : Theory.Env Unit (Obs xl nb ow nc) (BitVec xl) :=
  fun _ h => I.answer (m0, m0) h

/-- The same environment on the certificate's words (channel 0; nothing on any other). -/
def envInts {M : Type} (I : MemIf M xl nb) (m0 : M) : Theory.Env Nat (List Int) (List Int) :=
  fun c h => if c = 0 then rsInts (I.answer (m0, m0) (h.map (Obs.ofInts (ow := ow) (nc := nc)))) else []

/-- The environment after the requests `H` (oldest first). -/
def envMemH {M : Type} (I : MemIf M xl nb) (m0 : M) (H : List (Obs xl nb ow nc)) :
    Theory.Env Unit (Obs xl nb ow nc) (BitVec xl) :=
  fun _ h => I.answer (m0, m0) (H ++ h)

theorem envMemH_push {M : Type} (I : MemIf M xl nb) (m0 : M) (H : List (Obs xl nb ow nc)) (o : Obs xl nb ow nc) :
    (envMemH I m0 H).push () o = envMemH I m0 (H ++ [o]) := by
  funext x h
  simp [Theory.Env.push, envMemH]

theorem MemIf.after_append {M : Type} (I : MemIf M xl nb) :
    ∀ (p : M × M) (H l : List (Obs xl nb ow nc)), I.after p (H ++ l) = I.after (I.after p H) l
  | _, [], _ => rfl
  | (mp, mc), .mem a _ :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l
  | (mp, mc), .fetch _ :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l
  | (mp, mc), .wb _ _ :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l
  | (mp, mc), .idle :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l

/-- The memories after a list of records: each record's store, the earlier memory kept as the one
before the last store. -/
def MemIf.afterRecs {M : Type} (I : MemIf M xl nb) : M × M → List (Rec il xl nb ow nc) → M × M
  | p, [] => p
  | (_, mc), c :: cs => I.afterRecs (mc, I.store mc c.acc) cs

/-- **Records answered by the memory**: each record's instruction word is the memory's answer to
its fetch, its load data the memory's answer to its access (0 for no load), from the memories after
the earlier records. -/
def MemIf.RecsOK {M : Type} (I : MemIf M xl nb) : M × M → List (Rec il xl nb ow nc) → Prop
  | _, [] => True
  | (mp, mc), c :: cs =>
    c.insn.setWidth xl = I.fetch (if I.prefetch then mp else mc) c.pc
      ∧ c.ld = (if c.acc.rmask = 0 then 0 else I.load mc c.acc)
      ∧ I.RecsOK (mc, I.store mc c.acc) cs

theorem MemIf.recsOK_append {M : Type} (I : MemIf M xl nb) :
    ∀ (p : M × M) (l1 l2 : List (Rec il xl nb ow nc)),
      I.RecsOK p (l1 ++ l2) ↔ I.RecsOK p l1 ∧ I.RecsOK (I.afterRecs p l1) l2
  | _, [], _ => by simp [MemIf.RecsOK, MemIf.afterRecs]
  | (mp, mc), c :: l1, l2 => by
    simp only [List.cons_append, MemIf.RecsOK, MemIf.afterRecs]
    rw [MemIf.recsOK_append I _ l1 l2]
    simp only [and_assoc]

theorem MemIf.afterRecs_append {M : Type} (I : MemIf M xl nb) :
    ∀ (p : M × M) (l1 l2 : List (Rec il xl nb ow nc)), I.afterRecs p (l1 ++ l2) = I.afterRecs (I.afterRecs p l1) l2
  | _, [], _ => rfl
  | (mp, mc), c :: l1, l2 => by
    simp only [List.cons_append, MemIf.afterRecs]
    exact MemIf.afterRecs_append I _ l1 l2

theorem MemIf.after_events {M : Type} (I : MemIf M xl nb) (p : M × M) (c : Rec il xl nb ow nc) :
    I.after p (c.events.map (·.2.1)) = I.afterRecs p [c] := by
  obtain ⟨mp, mc⟩ := p
  rfl

/-- **Records answered by the memory obey the memory's environment** (after any history `H`). -/
theorem MemIf.obeysA_recs {M : Type} (I : MemIf M xl nb) (m0 : M) :
    ∀ (cs : List (Rec il xl nb ow nc)) (H : List (Obs xl nb ow nc)),
      I.RecsOK (I.after (m0, m0) H) cs →
      Theory.Spec.ObeysA (envMemH I m0 H) ((cs.map Rec.events).flatten)
  | [], _, _ => trivial
  | c :: cs, H, h => by
    rcases hp : I.after (m0, m0) H with ⟨mp, mc⟩
    rw [hp] at h
    obtain ⟨hf, hl, hcs⟩ := h
    simp only [List.map_cons, List.flatten_cons, Rec.events, List.cons_append, List.nil_append]
    refine ⟨?_, ?_, ?_, ?_⟩
    · simp only [envMemH, MemIf.answer, List.dropLast_concat, List.getLast?_concat, hp]
      exact hf
    · rw [envMemH_push]
      show c.ld = I.answer (m0, m0) ((H ++ [Obs.fetch c.fetch]) ++ [Obs.mem c.acc c.src])
      unfold MemIf.answer
      rw [List.dropLast_concat, List.getLast?_concat, MemIf.after_append, hp]
      simpa only [MemIf.after] using hl
    · rw [envMemH_push, envMemH_push]
      show (0 : BitVec xl) = I.answer (m0, m0) ((H ++ [Obs.fetch c.fetch] ++ [Obs.mem c.acc c.src]) ++ [Obs.wb c.ret c.csr])
      unfold MemIf.answer
      rw [List.getLast?_concat]
    · rw [envMemH_push, envMemH_push, envMemH_push]
      apply MemIf.obeysA_recs I m0 cs
      simp only [List.append_assoc, List.cons_append, List.nil_append]
      rw [MemIf.after_append, hp]
      simpa only [MemIf.after] using hcs

/-! ## The environment on the certificate's words -/

/-- An environment on the commit spec's events, read on the certificate's words (channel 0;
nothing on any other channel). -/
def encEnv (E : Theory.Env Unit (Obs xl nb ow nc) (BitVec xl)) : Theory.Env Nat (List Int) (List Int) :=
  fun c h => if c = 0 then rsInts (E () (h.map Obs.ofInts)) else []

theorem encEnv_push (E : Theory.Env Unit (Obs xl nb ow nc) (BitVec xl)) (o : Obs xl nb ow nc) (ho : o ≠ .idle) :
    (encEnv E).push 0 o.ints = encEnv (E.push () o) := by
  funext x h
  by_cases hx : x = 0
  · subst hx
    simp [Theory.Env.push, encEnv, ofInts_ints o ho]
  · simp [Theory.Env.push, encEnv, hx]

/-- **Events that obey an environment obey it on the certificate's words.** -/
theorem obeysA_encEnv :
    ∀ (E : Theory.Env Unit (Obs xl nb ow nc) (BitVec xl)) (l : List (Unit × (Obs xl nb ow nc × BitVec xl))),
      (∀ e ∈ l, e.2.1 ≠ .idle) → Theory.Spec.ObeysA E l →
      Theory.Spec.ObeysA (encEnv E) (l.map evInts)
  | _, [], _, _ => trivial
  | E, ((), (o, r)) :: l, hi, ⟨hr, hl⟩ => by
    have ho : o ≠ .idle := hi _ (List.mem_cons_self ..)
    refine ⟨?_, ?_⟩
    · simp [evInts, encEnv, ofInts_ints o ho, hr]
    · show Theory.Spec.ObeysA ((encEnv E).push 0 o.ints) (l.map evInts)
      rw [encEnv_push E o ho]
      exact obeysA_encEnv _ l (fun e he => hi e (List.mem_cons_of_mem _ he)) hl

theorem events_ne_idle (cs : List (Rec il xl nb ow nc)) : ∀ e ∈ (cs.map Rec.events).flatten, e.2.1 ≠ .idle := by
  intro e he
  simp only [List.mem_flatten, List.mem_map] at he
  obtain ⟨_, ⟨c, _, rfl⟩, he⟩ := he
  simp only [Rec.events, List.mem_cons, List.mem_nil_iff, or_false] at he
  rcases he with rfl | rfl | rfl <;> simp

theorem envMem_eq {M : Type} (I : MemIf M xl nb) (m0 : M) : envMem (ow := ow) (nc := nc) I m0 = envMemH I m0 [] := rfl

theorem envInts_eq {M : Type} (I : MemIf M xl nb) (m0 : M) : envInts (ow := ow) (nc := nc) I m0 = encEnv (envMem (ow := ow) (nc := nc) I m0) := rfl

/-! ## Through a certificate of the commit spec

A profile's certificate `C_P` is linked to its commit spec by a refinement `h : SpecRefines (spec P ow)
(specOf C_P sp) _` whose events map one to one (`OneToOne`: each event is the certificate's channel-0
event presenting `Obs.ints` and taking `rsInts`). The counting reference's run seen through
`(V.map ow).map h` is then a run of the certificate's spec: it refines it (`View.refinesC`), its events
present the records' words (`View.annotC`, `View.streamC`), and it obeys the memory's environment on the
certificate's words (`View.obeysC`). These are `hP` and `hEP` of `fast_rtl_streams`, once per profile. -/

section Cert

variable {S2 : Type} {sp2 : Theory.Spec S2 Nat (List Int) (List Int)}

/-- The words a record's events present on the certificate's channel 0. -/
def recInts (c : Rec il xl nb ow nc) : List (Nat × (List Int × List Int)) := c.events.map evInts

theorem View.step_ofC (P : Sem A il xl nb nc) (h32 : il ≤ xl) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P ow) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) {r r' : Ref} (k : BitVec ow)
    (hs : V.StepOK P r r') :
    sp2.Valid (((V.map ow).map h).st (r, k)) (((V.map ow).map h).evs (r, k))
      ∧ ((V.map ow).map h).st (r', V.count r k) = sp2.run (((V.map ow).map h).st (r, k)) (((V.map ow).map h).evs (r, k))
      ∧ sp2.annot (((V.map ow).map h).st (r, k)) (((V.map ow).map h).evs (r, k))
        = ((V.recs P (r, k)).map recInts).flatten := by
  obtain ⟨hv, hr, ha⟩ := V.step_of P h32 k hs
  have hrm := h.run_map ((V.map ow).evs (r, k)) ((V.map ow).st (r, k)) trivial hv
  refine ⟨hrm.1, ?_, ?_⟩
  · show h.π ((V.map ow).st (r', V.count r k)) = _
    rw [hr]; exact hrm.2
  · show sp2.annot (h.π ((V.map ow).st (r, k))) (h.decList ((V.map ow).st (r, k)) ((V.map ow).evs (r, k))) = _
    rw [Theory.SpecRefines.OneToOne.annot h ho _ _ trivial hv, ha]
    simp only [recInts, evInts, List.map_flatten, List.map_map]
    rfl

/-- The step obligations of the counting reference through a certificate, from the reference's. -/
theorem View.cstepC (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P ow) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r') :
    ∀ p : Ref × BitVec ow, I p.1 → (V.cref R ow).done p = false → ∀ p', (V.cref R ow).step p = some p' →
      I p'.1 ∧ sp2.Valid (((V.map ow).map h).st p) (((V.map ow).map h).evs p)
        ∧ ((V.map ow).map h).st p' = sp2.run (((V.map ow).map h).st p) (((V.map ow).map h).evs p)
        ∧ sp2.annot (((V.map ow).map h).st p) (((V.map ow).map h).evs p) = ((V.recs P p).map recInts).flatten := by
  intro p hI hd p' hs
  obtain ⟨hs1, hs2⟩ := V.cref_step R hs
  obtain ⟨hI', hok⟩ := hstep p.1 hI hd p'.1 hs1
  obtain ⟨hv, hr, ha⟩ := V.step_ofC P h32 h ho p.2 hok
  have e : p' = (p'.1, V.count p.1 p.2) := by rw [← hs2]
  refine ⟨hI', hv, ?_, ha⟩
  rw [e]; exact hr

/-- **The counting reference's run refines the certificate's spec** (`hP`). -/
theorem View.refinesC (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P ow) sp2 (fun _ => True)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (k0 : BitVec ow) : ((V.cref R ow).exec ((V.map ow).map h) (r0, k0)).Refines sp2 := by
  rw [IsaRef.exec_map]
  exact Theory.Exec.map_refines h (V.refines P h32 R I hstep h0 k0) trivial

theorem View.annotC (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P ow) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (k0 : BitVec ow) (n : Nat) :
    sp2.annot (((V.cref R ow).exec ((V.map ow).map h) (r0, k0)).arch ((V.cref R ow).exec ((V.map ow).map h) (r0, k0)).R0)
        (((V.cref R ow).exec ((V.map ow).map h) (r0, k0)).upTo n)
      = (((V.cref R ow).trace (V.recs P) (r0, k0) n).map recInts).flatten := by
  rw [← (V.cref R ow).trace_map (V.recs P) recInts (r0, k0) n,
    show (((V.cref R ow).trace (fun s => (V.recs P s).map recInts) (r0, k0) n).flatten)
      = (V.cref R ow).trace (fun s => ((V.recs P s).map recInts).flatten) (r0, k0) n from
      (View.annot.trace_flatten (V.cref R ow) _ (r0, k0) n).symm]
  exact (V.cref R ow).exec_annot ((V.map ow).map h) (fun p => I p.1) (fun s => ((V.recs P s).map recInts).flatten)
    (V.cstepC P h32 R h ho I hstep) h0 n

/-- **The run's stream on the certificate is the records' words.** -/
theorem View.streamC (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P ow) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (k0 : BitVec ow) (n x : Nat) :
    ((V.cref R ow).exec ((V.map ow).map h) (r0, k0)).stream sp2 x n
      = Theory.Spec.chanOf x (((V.cref R ow).trace (V.recs P) (r0, k0) n).map recInts).flatten := by
  unfold Theory.Exec.stream
  rw [Theory.Spec.chan_eq_annot, View.annotC P h32 R V h ho I hstep h0 k0 n]

/-- **The run obeys the memory's environment on the certificate's words** (`hEP`), when the records
are answered by the memory. -/
theorem View.obeysC {M : Type} (P : Sem A il xl nb nc) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P ow) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (k0 : BitVec ow) (Mi : MemIf M xl nb) (m0 : M)
    (hrecs : ∀ n, Mi.RecsOK (m0, m0) ((V.cref R ow).trace (V.recs P) (r0, k0) n)) :
    ((V.cref R ow).exec ((V.map ow).map h) (r0, k0)).Obeys sp2 (envInts (ow := ow) (nc := nc) Mi m0) := by
  intro n
  rw [Theory.Spec.obeys_iff_annot, View.annotC P h32 R V h ho I hstep h0 k0 n, envInts_eq]
  have e : (((V.cref R ow).trace (V.recs P) (r0, k0) n).map recInts).flatten
      = ((((V.cref R ow).trace (V.recs P) (r0, k0) n).map Rec.events).flatten).map evInts := by
    simp only [recInts, List.map_flatten, List.map_map]; rfl
  rw [e]
  exact obeysA_encEnv _ _ (events_ne_idle _) (MemIf.obeysA_recs Mi m0 _ [] (hrecs n))

end Cert

end LIFT.Commit
