/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT's commit level: one commit record per instruction (milestone M3c, instance B)

`RTL.lean` states LIFT's RTL theorem once for every spec. Instance A is a core's own bus-level spec
(written where the core is verified). This file is instance B's spec, the commit level: a core retires one instruction at a
time and reports it on an RVFI-style port (RISC-V Formal Interface: `rvfi_valid`, `rvfi_pc_rdata`,
`rvfi_insn`, `rvfi_rd_addr/wdata`, `rvfi_mem_*`, `rvfi_trap`, `rvfi_pc_wdata`). The spec is one per
profile, not per core: a second core of the same profile needs only its observation map (its RVFI
signals as the words below) and one refinement check.

## The spec

- `Sem A xl nb`: a profile's semantics at commit level, over its architectural state `A` (the pc,
  the registers, and whatever else the profile keeps), with `xl`-bit registers and addresses and
  `nb` byte lanes per memory word. For an instruction word `w` from a state `a`: the memory access it
  makes (`acc`, all zero when none), and, given the word its load read (`d`), its retirement (`ret`:
  the register written, the value, whether it traps, the next pc) and the next state (`next`). A trap
  halts: the spec stops in `halted`.
- `spec P`: the channel spec (`HDLProof.Theory.Spec`). It has ONE channel. Each instruction is three
  events on it, in order:
  - **fetch** presents the pc and takes the instruction word (as the core fetched it);
  - **mem** presents the access (word address, read mask, write mask, the written bytes in their
    lanes, 0 elsewhere) and takes the word the load read (0 for no load);
  - **wb** presents the retirement (rd, the value written, trap, the next pc) and takes 0.
  The instruction word and the load data are inputs: the spec keeps no memory. They are one
  channel's responses because an environment answers each channel from that channel's own history
  (`Theory.Env`): the memory's answer to a fetch or a load depends on the earlier stores, which are
  on this channel. Every output is a function of the state (the spec is Moore), and one channel is
  confluent alone, so `sym_refmap specfacts` holds for the spec's certificate.
- `St`: the phase, the architectural state, and the word and load data taken so far in the current
  instruction (0 between instructions: the wb event clears them).
- `Rec`: one commit record (pc, word, access, load data, retirement); `Rec.events` its three events.

## The model's side, once per profile and reference

- `View`: how a reference's run is seen at commit level: the commit state of each reference state,
  and, for each step, the instruction it retires (its word and its load data) or none (an internal
  step, e.g. a reset fetch).
- `View.refines`: the reference's run refines `spec P`, from one obligation per step (the
  architectural state after the step is `P.next`'s, or the halted state after a trap).
- `View.annot`, `View.stream`: under the same obligations the run's stream is the reference's own
  record of commit records (`IsaRef.trace` of `View.recs`).

## The words a certificate presents

`Obs.ints`: the standard layout of an event's observed words, five words `[tag, w1, w2, w3, w4]`
(fetch: `[0, pc, 0, 0, 0]`; mem: `[1, addr, rmask, wmask, wdata]`; wb: `[2, rd, value, trap,
pc_next]`). The commit spec's certificate presents these outputs; a core's observation map reads its
RVFI port into the same five words. `Obs.ofInts` reads them back (`ofInts_ints`).

## The memory hypothesis

`MemIf`: what a fetch and a load read from a memory and what a store writes. `envMem`: the
environment that answers each fetch and load from the memory after the earlier stores. With
`prefetch` set, a fetch reads the memory before the previous instruction's store, as a core that
fetches the next word before an instruction's data access does. `envInts` is the same on
the certificate's words.

## Through a certificate of the spec (`hP` and `hEP` of `fast_rtl_streams`)

Given a one-to-one refinement of `spec P` by a certificate's channel spec (`SpecRefines` with
`OneToOne`, words `Obs.ints`, responses `rsInts`), proved once per profile: `View.refinesC` (the
reference's run refines the certificate: `hP`), `View.streamC` (its stream is the records' words,
`recInts`), `View.obeysC` (it obeys the memory on the certificate's words: `hEP`).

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

/-- An instruction's retirement: the register written (0 for none), its value (0 when rd is 0),
whether it traps, and the next pc. -/
structure Ret (xl : Nat) where
  rd     : BitVec 5
  value  : BitVec xl
  trap   : Bool
  pcNext : BitVec xl
  deriving DecidableEq, Repr

/-- **A profile's semantics at commit level**, over the architectural state `A`. -/
structure Sem (A : Type) (il xl nb : Nat) where
  /-- the pc of the next instruction -/
  pc     : A → BitVec xl
  /-- the access the instruction `w` makes -/
  acc    : A → BitVec il → Acc xl nb
  /-- its retirement, given the word its load read -/
  ret    : A → BitVec il → BitVec xl → Ret xl
  /-- the state after it (when it does not trap) -/
  next   : A → BitVec il → BitVec xl → A
  /-- the state after a trap -/
  halted : A

/-- The commit spec's state. -/
structure St (A : Type) (il xl : Nat) where
  ph   : Phase
  a    : A
  insn : BitVec il
  ld   : BitVec xl

/-- What an event presents. -/
inductive Obs (xl nb : Nat) where
  | fetch (pc : BitVec xl)
  | mem (acc : Acc xl nb)
  | wb (ret : Ret xl)
  /-- what the halted spec presents (never on an allowed event) -/
  | idle
  deriving DecidableEq, Repr

variable {A : Type} {il xl nb : Nat}

/-- The state after an instruction's wb event: halted after a trap, else at the next fetch with
the next architectural state. The word and the load data are cleared. -/
def Sem.after (P : Sem A il xl nb) (a : A) (w : BitVec il) (d : BitVec xl) : St A il xl :=
  if (P.ret a w d).trap then ⟨.halt, P.halted, 0, 0⟩ else ⟨.fetch, P.next a w d, 0, 0⟩

/-- **The commit spec of a profile**: one channel; fetch, mem and wb events in turn; halted after a
trap. -/
def spec (P : Sem A il xl nb) : Theory.Spec (St A il xl) Unit (Obs xl nb) (BitVec xl) where
  en s _ := s.ph != .halt
  out s _ := match s.ph with
    | .fetch => .fetch (P.pc s.a)
    | .mem => .mem (P.acc s.a s.insn)
    | .wb => .wb (P.ret s.a s.insn s.ld)
    | .halt => .idle
  δ s _ r := match s.ph with
    | .fetch => { s with ph := .mem, insn := r.setWidth il }
    | .mem => { s with ph := .wb, ld := r }
    | .wb => P.after s.a s.insn s.ld
    | .halt => s

/-- One commit record: the instruction's pc, its word, its access, the word its load read and its
retirement. -/
structure Rec (il xl nb : Nat) where
  pc   : BitVec xl
  insn : BitVec il
  acc  : Acc xl nb
  ld   : BitVec xl
  ret  : Ret xl
  deriving DecidableEq, Repr

/-- A record's three events, each with what it presents and what it takes. -/
def Rec.events (c : Rec il xl nb) : List (Unit × (Obs xl nb × BitVec xl)) :=
  [((), (.fetch c.pc, c.insn.setWidth xl)), ((), (.mem c.acc, c.ld)), ((), (.wb c.ret, 0))]

/-- The record of the instruction `w` with load data `d` from `a`. -/
def Sem.record (P : Sem A il xl nb) (a : A) (w : BitVec il) (d : BitVec xl) : Rec il xl nb :=
  ⟨P.pc a, w, P.acc a w, d, P.ret a w d⟩

/-- The events of one instruction. -/
def insnEvs (w : BitVec il) (d : BitVec xl) : List (Theory.Ev Unit (BitVec xl)) :=
  [((), w.setWidth xl), ((), d), ((), 0)]

theorem setWidth_setWidth_le (h : il ≤ xl) (w : BitVec il) : (w.setWidth xl).setWidth il = w := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.getLsbD_setWidth]
  have : i < xl := by omega
  simp [hi, this]

/-- **One instruction from a fetch state**: its three events are allowed, end in `P.after`, and
present its record. -/
theorem insn_step (P : Sem A il xl nb) (h32 : il ≤ xl) (a : A) (i0 : BitVec il) (l0 : BitVec xl)
    (w : BitVec il) (d : BitVec xl) :
    (spec P).Valid ⟨.fetch, a, i0, l0⟩ (insnEvs w d)
      ∧ (spec P).run ⟨.fetch, a, i0, l0⟩ (insnEvs w d) = P.after a w d
      ∧ (spec P).annot ⟨.fetch, a, i0, l0⟩ (insnEvs w d) = (P.record a w d).events := by
  refine ⟨⟨rfl, rfl, rfl, trivial⟩, ?_, ?_⟩
  · simp only [insnEvs, Theory.Spec.run, spec, setWidth_setWidth_le h32]
  · simp only [insnEvs, Theory.Spec.annot, spec, Sem.record, Rec.events, setWidth_setWidth_le h32]

/-! ## A reference's run at commit level -/

/-- **How a reference's run is seen at commit level**: the commit state of each reference state,
and the instruction the step from it retires (its word, as fetched, and its load data), or none
for a step that retires no instruction. -/
structure View (Ref A : Type) (il xl : Nat) where
  st  : Ref → St A il xl
  ins : Ref → Option (BitVec il × BitVec xl)

variable {Ref : Type}

/-- The events of the step from `r`. -/
def View.evs (V : View Ref A il xl) (r : Ref) : List (Theory.Ev Unit (BitVec xl)) :=
  match V.ins r with
  | some (w, d) => insnEvs w d
  | none => []

/-- The view as a map of the reference's runs into the commit spec. -/
def View.map (V : View Ref A il xl) : EventMap Ref (St A il xl) Unit (BitVec xl) := ⟨V.st, V.evs⟩

/-- The commit records of the step from `r`: one, or none. -/
def View.recs (P : Sem A il xl nb) (V : View Ref A il xl) (r : Ref) : List (Rec il xl nb) :=
  match V.ins r with
  | some (w, d) => [P.record (V.st r).a w d]
  | none => []

/-- **The obligation of one step**: a step that retires an instruction starts at a fetch and ends
in `P.after`; a step that retires none leaves the commit state. -/
def View.StepOK (P : Sem A il xl nb) (V : View Ref A il xl) (r r' : Ref) : Prop :=
  match V.ins r with
  | some (w, d) => (V.st r).ph = .fetch ∧ V.st r' = P.after (V.st r).a w d
  | none => V.st r' = V.st r

theorem View.step_of (P : Sem A il xl nb) (h32 : il ≤ xl) (V : View Ref A il xl) {r r' : Ref}
    (h : V.StepOK P r r') :
    (spec P).Valid (V.map.st r) (V.map.evs r) ∧ V.map.st r' = (spec P).run (V.map.st r) (V.map.evs r)
      ∧ (spec P).annot (V.map.st r) (V.map.evs r) = ((V.recs P r).map Rec.events).flatten := by
  unfold View.StepOK at h
  simp only [View.map, View.evs, View.recs]
  split at h
  · rename_i w d hins
    obtain ⟨hph, hs⟩ := h
    have e : V.st r = ⟨.fetch, (V.st r).a, (V.st r).insn, (V.st r).ld⟩ := by
      cases hst : V.st r; simp_all
    obtain ⟨hv, hr, ha⟩ := insn_step P h32 (V.st r).a (V.st r).insn (V.st r).ld w d
    rw [e]
    refine ⟨hv, ?_, ?_⟩
    · rw [hr, hs]
    · simp only [ha, List.map_cons, List.map_nil, List.flatten_cons, List.flatten_nil, List.append_nil]
  · exact ⟨trivial, h, rfl⟩

/-- **The reference's run refines the commit spec** (`hP` of `fast_rtl_streams`, before the
certificate), from one obligation per step taken from a state with `I`. -/
theorem View.refines (P : Sem A il xl nb) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) : (R.exec V.map r0).Refines (spec P) :=
  R.exec_refines V.map I (fun r hI hd r' hs =>
    let ⟨hI', hok⟩ := hstep r hI hd r' hs
    let ⟨hv, hr, _⟩ := V.step_of P h32 hok
    ⟨hI', hv, hr⟩) h0

/-- **The run's events are the reference's commit records**: under `View.refines`'s obligations,
the run's events so far, each with what it presents, are the events of the records of the steps
so far. -/
theorem View.annot (P : Sem A il xl nb) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (n : Nat) :
    (spec P).annot ((R.exec V.map r0).arch (R.exec V.map r0).R0) ((R.exec V.map r0).upTo n)
      = ((R.trace (V.recs P) r0 n).map Rec.events).flatten := by
  rw [← R.trace_map (V.recs P) Rec.events r0 n]
  rw [show ((R.trace (fun s => (V.recs P s).map Rec.events) r0 n).flatten)
      = R.trace (fun s => ((V.recs P s).map Rec.events).flatten) r0 n from (trace_flatten R _ r0 n).symm]
  exact R.exec_annot V.map I (fun s => ((V.recs P s).map Rec.events).flatten)
    (fun r hI hd r' hs =>
      let ⟨hI', hok⟩ := hstep r hI hd r' hs
      let ⟨hv, hr, ha⟩ := V.step_of P h32 hok
      ⟨hI', hv, hr, ha⟩) h0 n
where
  trace_flatten {β : Type} (R : IsaRef Ref) (f : Ref → List (List β)) (r : Ref) :
      ∀ n, R.trace (fun s => (f s).flatten) r n = (R.trace f r n).flatten
    | 0 => rfl
    | n + 1 => by
      simp only [IsaRef.trace, List.flatten_append, trace_flatten R f r n]
      split <;> simp

/-- **The run's stream is the reference's commit records**: the run's one stream, as a run of the
commit spec, is the events of the records of the steps so far. -/
theorem View.stream (P : Sem A il xl nb) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (n : Nat) :
    (R.exec V.map r0).stream (spec P) () n
      = ((R.trace (V.recs P) r0 n).map Rec.events).flatten.map (·.2) := by
  unfold Theory.Exec.stream
  rw [Theory.Spec.chan_eq_annot, View.annot P h32 R V I hstep h0 n]
  simp only [Theory.Spec.chanOf]
  generalize ((R.trace (V.recs P) r0 n).map Rec.events).flatten = l
  induction l with
  | nil => rfl
  | cons e l ih => simp [ih]

/-! ## The certificate's words -/

/-- An event's observed words, in the commit spec certificate's layout `[tag, w1, w2, w3, w4]`. -/
def Obs.ints : Obs xl nb → List Int
  | .fetch pc => [0, pc.toNat, 0, 0, 0]
  | .mem a => [1, a.addr.toNat, a.rmask.toNat, a.wmask.toNat, a.wdata.toNat]
  | .wb r => [2, r.rd.toNat, r.value.toNat, (r.trap.toNat : Int), r.pcNext.toNat]
  | .idle => [3, 0, 0, 0, 0]

/-- The observed words read back. -/
def Obs.ofInts (l : List Int) : Obs xl nb :=
  let w (k : Nat) : Int := l.getD k 0
  if w 0 = 0 then .fetch (BitVec.ofInt xl (w 1))
  else if w 0 = 1 then .mem ⟨BitVec.ofInt xl (w 1), BitVec.ofInt nb (w 2), BitVec.ofInt nb (w 3),
    BitVec.ofInt xl (w 4)⟩
  else if w 0 = 2 then .wb ⟨BitVec.ofInt 5 (w 1), BitVec.ofInt xl (w 2), w 3 != 0, BitVec.ofInt xl (w 4)⟩
  else .idle

theorem ofInt_toNat {w : Nat} (x : BitVec w) : BitVec.ofInt w (x.toNat : Int) = x := by
  rw [BitVec.ofInt_natCast, BitVec.ofNat_toNat, BitVec.setWidth_eq]

theorem ofInts_ints (o : Obs xl nb) (h : o ≠ .idle) : Obs.ofInts (o.ints) = o := by
  cases o with
  | fetch pc => simp [Obs.ints, Obs.ofInts, ofInt_toNat]
  | mem a => simp [Obs.ints, Obs.ofInts, ofInt_toNat]
  | wb r =>
    obtain ⟨rd, v, t, p⟩ := r
    cases t <;> simp [Obs.ints, Obs.ofInts, ofInt_toNat]
  | idle => exact absurd rfl h

/-- A response word as the certificate's response words. -/
def rsInts (r : BitVec xl) : List Int := [(r.toNat : Int)]

/-- An annotated event as the certificate's channel 0 event. -/
def evInts (e : Unit × (Obs xl nb × BitVec xl)) : Nat × (List Int × List Int) :=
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
def MemIf.after {M : Type} (I : MemIf M xl nb) : M × M → List (Obs xl nb) → M × M
  | p, [] => p
  | (_, m), .mem a :: h => I.after (m, I.store m a) h
  | p, _ :: h => I.after p h

/-- The answer to the last of the requests `h` (oldest first), from the memories `p`: a fetch reads
its word, a load its word, anything else 0. -/
def MemIf.answer {M : Type} (I : MemIf M xl nb) (p : M × M) (h : List (Obs xl nb)) : BitVec xl :=
  let q := I.after p h.dropLast
  match h.getLast? with
  | some (.fetch pc) => I.fetch (if I.prefetch then q.1 else q.2) pc
  | some (.mem a) => if a.rmask = 0 then 0 else I.load q.2 a
  | _ => 0

/-- **The memory as an environment**: each fetch and load is answered from the memory `m0` after
the earlier stores. -/
def envMem {M : Type} (I : MemIf M xl nb) (m0 : M) : Theory.Env Unit (Obs xl nb) (BitVec xl) :=
  fun _ h => I.answer (m0, m0) h

/-- The same environment on the certificate's words (channel 0; nothing on any other). -/
def envInts {M : Type} (I : MemIf M xl nb) (m0 : M) : Theory.Env Nat (List Int) (List Int) :=
  fun c h => if c = 0 then rsInts (I.answer (m0, m0) (h.map Obs.ofInts)) else []


/-- The environment after the requests `H` (oldest first). -/
def envMemH {M : Type} (I : MemIf M xl nb) (m0 : M) (H : List (Obs xl nb)) :
    Theory.Env Unit (Obs xl nb) (BitVec xl) :=
  fun _ h => I.answer (m0, m0) (H ++ h)

theorem envMemH_push {M : Type} (I : MemIf M xl nb) (m0 : M) (H : List (Obs xl nb)) (o : Obs xl nb) :
    (envMemH I m0 H).push () o = envMemH I m0 (H ++ [o]) := by
  funext x h
  simp [Theory.Env.push, envMemH]

theorem MemIf.after_append {M : Type} (I : MemIf M xl nb) :
    ∀ (p : M × M) (H l : List (Obs xl nb)), I.after p (H ++ l) = I.after (I.after p H) l
  | _, [], _ => rfl
  | (mp, mc), .mem a :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l
  | (mp, mc), .fetch _ :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l
  | (mp, mc), .wb _ :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l
  | (mp, mc), .idle :: H, l => by simp only [List.cons_append, MemIf.after]; exact MemIf.after_append I _ H l

/-- The memories after a list of records: each record's store, the earlier memory kept as the one
before the last store. -/
def MemIf.afterRecs {M : Type} (I : MemIf M xl nb) : M × M → List (Rec il xl nb) → M × M
  | p, [] => p
  | (_, mc), c :: cs => I.afterRecs (mc, I.store mc c.acc) cs

/-- **Records answered by the memory**: each record's instruction word is the memory's answer to
its fetch, its load data the memory's answer to its access (0 for no load), from the memories after
the earlier records. -/
def MemIf.RecsOK {M : Type} (I : MemIf M xl nb) : M × M → List (Rec il xl nb) → Prop
  | _, [] => True
  | (mp, mc), c :: cs =>
    c.insn.setWidth xl = I.fetch (if I.prefetch then mp else mc) c.pc
      ∧ c.ld = (if c.acc.rmask = 0 then 0 else I.load mc c.acc)
      ∧ I.RecsOK (mc, I.store mc c.acc) cs

theorem MemIf.recsOK_append {M : Type} (I : MemIf M xl nb) :
    ∀ (p : M × M) (l1 l2 : List (Rec il xl nb)),
      I.RecsOK p (l1 ++ l2) ↔ I.RecsOK p l1 ∧ I.RecsOK (I.afterRecs p l1) l2
  | _, [], _ => by simp [MemIf.RecsOK, MemIf.afterRecs]
  | (mp, mc), c :: l1, l2 => by
    simp only [List.cons_append, MemIf.RecsOK, MemIf.afterRecs]
    rw [MemIf.recsOK_append I _ l1 l2]
    simp only [and_assoc]

theorem MemIf.afterRecs_append {M : Type} (I : MemIf M xl nb) :
    ∀ (p : M × M) (l1 l2 : List (Rec il xl nb)), I.afterRecs p (l1 ++ l2) = I.afterRecs (I.afterRecs p l1) l2
  | _, [], _ => rfl
  | (mp, mc), c :: l1, l2 => by
    simp only [List.cons_append, MemIf.afterRecs]
    exact MemIf.afterRecs_append I _ l1 l2

theorem MemIf.after_events {M : Type} (I : MemIf M xl nb) (p : M × M) (c : Rec il xl nb) :
    I.after p (c.events.map (·.2.1)) = I.afterRecs p [c] := by
  obtain ⟨mp, mc⟩ := p
  rfl

/-- **Records answered by the memory obey the memory's environment** (after any history `H`). -/
theorem MemIf.obeysA_recs {M : Type} (I : MemIf M xl nb) (m0 : M) :
    ∀ (cs : List (Rec il xl nb)) (H : List (Obs xl nb)),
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
      show c.ld = I.answer (m0, m0) ((H ++ [Obs.fetch c.pc]) ++ [Obs.mem c.acc])
      unfold MemIf.answer
      rw [List.dropLast_concat, List.getLast?_concat, MemIf.after_append, hp]
      simpa only [MemIf.after] using hl
    · rw [envMemH_push, envMemH_push]
      show (0 : BitVec xl) = I.answer (m0, m0) ((H ++ [Obs.fetch c.pc] ++ [Obs.mem c.acc]) ++ [Obs.wb c.ret])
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
def encEnv (E : Theory.Env Unit (Obs xl nb) (BitVec xl)) : Theory.Env Nat (List Int) (List Int) :=
  fun c h => if c = 0 then rsInts (E () (h.map Obs.ofInts)) else []

theorem encEnv_push (E : Theory.Env Unit (Obs xl nb) (BitVec xl)) (o : Obs xl nb) (ho : o ≠ .idle) :
    (encEnv E).push 0 o.ints = encEnv (E.push () o) := by
  funext x h
  by_cases hx : x = 0
  · subst hx
    simp [Theory.Env.push, encEnv, ofInts_ints o ho]
  · simp [Theory.Env.push, encEnv, hx]

/-- **Events that obey an environment obey it on the certificate's words.** -/
theorem obeysA_encEnv :
    ∀ (E : Theory.Env Unit (Obs xl nb) (BitVec xl)) (l : List (Unit × (Obs xl nb × BitVec xl))),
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

theorem events_ne_idle (cs : List (Rec il xl nb)) : ∀ e ∈ (cs.map Rec.events).flatten, e.2.1 ≠ .idle := by
  intro e he
  simp only [List.mem_flatten, List.mem_map] at he
  obtain ⟨_, ⟨c, _, rfl⟩, he⟩ := he
  simp only [Rec.events, List.mem_cons, List.mem_nil_iff, or_false] at he
  rcases he with rfl | rfl | rfl <;> simp

theorem envMem_eq {M : Type} (I : MemIf M xl nb) (m0 : M) : envMem I m0 = envMemH I m0 [] := rfl

theorem envInts_eq {M : Type} (I : MemIf M xl nb) (m0 : M) : envInts I m0 = encEnv (envMem I m0) := rfl

/-! ## Through a certificate of the commit spec

A profile's certificate `C_P` is linked to its commit spec by a refinement `h : SpecRefines (spec P)
(specOf C_P sp) _` whose events map one to one (`OneToOne`: each event is the certificate's channel-0
event presenting `Obs.ints` and taking `rsInts`). The reference's run seen through `V.map.map h` is then
a run of the certificate's spec: it refines it (`View.refinesC`), its events present the records'
words (`View.annotC`, `View.streamC`), and it obeys the memory's environment on the certificate's
words (`View.obeysC`). These are `hP` and `hEP` of `fast_rtl_streams`, once per profile. -/

section Cert

variable {S2 : Type} {sp2 : Theory.Spec S2 Nat (List Int) (List Int)}

/-- The words a record's events present on the certificate's channel 0. -/
def recInts (c : Rec il xl nb) : List (Nat × (List Int × List Int)) := c.events.map evInts

theorem View.step_ofC (P : Sem A il xl nb) (h32 : il ≤ xl) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) {r r' : Ref}
    (hs : V.StepOK P r r') :
    sp2.Valid ((V.map.map h).st r) ((V.map.map h).evs r)
      ∧ (V.map.map h).st r' = sp2.run ((V.map.map h).st r) ((V.map.map h).evs r)
      ∧ sp2.annot ((V.map.map h).st r) ((V.map.map h).evs r) = ((V.recs P r).map recInts).flatten := by
  obtain ⟨hv, hr, ha⟩ := V.step_of P h32 hs
  have hrm := h.run_map (V.map.evs r) (V.map.st r) trivial hv
  refine ⟨hrm.1, ?_, ?_⟩
  · show h.π (V.map.st r') = _
    rw [hr]; exact hrm.2
  · show sp2.annot (h.π (V.map.st r)) (h.decList (V.map.st r) (V.map.evs r)) = _
    rw [Theory.SpecRefines.OneToOne.annot h ho _ _ trivial hv, ha]
    simp only [recInts, evInts, List.map_flatten, List.map_map]
    rfl

/-- **The reference's run refines the certificate's spec** (`hP`). -/
theorem View.refinesC (P : Sem A il xl nb) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P) sp2 (fun _ => True)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) : (R.exec (V.map.map h) r0).Refines sp2 := by
  rw [IsaRef.exec_map]
  exact Theory.Exec.map_refines h (V.refines P h32 R I hstep h0) trivial

theorem View.annotC (P : Sem A il xl nb) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (n : Nat) :
    sp2.annot ((R.exec (V.map.map h) r0).arch (R.exec (V.map.map h) r0).R0) ((R.exec (V.map.map h) r0).upTo n)
      = ((R.trace (V.recs P) r0 n).map recInts).flatten := by
  rw [← R.trace_map (V.recs P) recInts r0 n,
    show ((R.trace (fun s => (V.recs P s).map recInts) r0 n).flatten)
      = R.trace (fun s => ((V.recs P s).map recInts).flatten) r0 n from
      (View.annot.trace_flatten R _ r0 n).symm]
  exact R.exec_annot (V.map.map h) I (fun s => ((V.recs P s).map recInts).flatten)
    (fun r hI hd r' hs =>
      let ⟨hI', hok⟩ := hstep r hI hd r' hs
      let ⟨hv, hr, ha⟩ := V.step_ofC P h32 h ho hok
      ⟨hI', hv, hr, ha⟩) h0 n

/-- **The run's stream on the certificate is the records' words.** -/
theorem View.streamC (P : Sem A il xl nb) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (n x : Nat) :
    (R.exec (V.map.map h) r0).stream sp2 x n
      = Theory.Spec.chanOf x ((R.trace (V.recs P) r0 n).map recInts).flatten := by
  unfold Theory.Exec.stream
  rw [Theory.Spec.chan_eq_annot, View.annotC P h32 R V h ho I hstep h0 n]

/-- **The run obeys the memory's environment on the certificate's words** (`hEP`), when the records
are answered by the memory. -/
theorem View.obeysC {M : Type} (P : Sem A il xl nb) (h32 : il ≤ xl) (R : IsaRef Ref) (V : View Ref A il xl)
    (h : Theory.SpecRefines (spec P) sp2 (fun _ => True))
    (ho : h.OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r)) (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' → I r' ∧ V.StepOK P r r')
    {r0 : Ref} (h0 : I r0) (Mi : MemIf M xl nb) (m0 : M)
    (hrecs : ∀ n, Mi.RecsOK (m0, m0) (R.trace (V.recs P) r0 n)) :
    (R.exec (V.map.map h) r0).Obeys sp2 (envInts Mi m0) := by
  intro n
  rw [Theory.Spec.obeys_iff_annot, View.annotC P h32 R V h ho I hstep h0 n, envInts_eq]
  have e : ((R.trace (V.recs P) r0 n).map recInts).flatten
      = (((R.trace (V.recs P) r0 n).map Rec.events).flatten).map evInts := by
    simp only [recInts, List.map_flatten, List.map_map]; rfl
  rw [e]
  exact obeysA_encEnv _ _ (events_ne_idle _) (MemIf.obeysA_recs Mi m0 _ [] (hrecs n))

end Cert

end LIFT.Commit
