/-
# One cycle of a closed-loop run

`cycleStep ctx E` is one cycle on engine `E` (`Compiler/Engine`: a route's step on a state of
its own kind), as a pure function. The driver (`sim/cert_run.lean`) iterates it and does the
I/O (traces, VCD, checkpoints, lockstep).

1. The inputs: the stimulus's for this cycle (or all zero), then the bind file's constants and
   reset, then every bus's `ready = 0`, `rdata = 0`. This is the GUESS.
2. Step on the guess. Its outputs are the outputs before the edge.
3. After reset: stop before the edge on a `stop-output`. For each bus, a raised `valid` starts a
   request (its wait drawn from the bus's latency), or must repeat the pending one
   (`protocol` otherwise); a fetch of a `break` address stops before the edge.
4. A request whose wait has run out completes now: the inputs get `ready = 1` and, for a read,
   the word on `rdata`. An address that names nothing is a `bus-error` (before the edge).
5. When a request completed, step again on the final inputs. The outputs must equal the
   guess's: the host decided on them. A design whose outputs depend on `ready` or `rdata` in
   the same cycle stops with `mealy`.
   An engine with a `peek` (vc) does steps 2 and 5 without stepping twice from one state: it
   peeks with the guess (outputs, no edge), peeks again with the final inputs when a request
   completed (the `mealy` check), and takes the one step from there. Each state is used once,
   so vc updates its environment in place.
   A MOORE design (`ctx.moore`: `Compiler/Moore`'s `isMoore`, which the driver checks) has no
   output that depends on an input in the same cycle, so the outputs on the guess are the
   outputs on the final inputs: the cycle evaluates the outputs once and takes one step with the
   final inputs, with no second evaluation and no `mealy` check. The driver gives an engine with
   no peek of its own a Moore peek (`SelectedEngine.mooreEngine`: the outputs of the design's
   output cone, not a whole step); an engine with no peek at all steps on the guess and, when a
   request completed, once more on the final inputs (the next state), without the check.
   `Run/Sound`'s `cycleStep_stepFinal`: the host's plan, on the outputs a cycle records, gives
   the inputs it applied.
6. Commit: the next state, and each completed write (memory, console, `exit`, a register). A
   write to a `rom` region stops with `rom-write`, a write to `exit` with `exit`, and a data
   access to a `watch` word with `watchpoint`, all after the edge.

`applied` says whether the cycle's edge was committed. Statuses stop the run; `none` continues.
-/
import HDLProof.Run.Host
import LeanSemanticPrimitives.Compiler.Engine
import HDLProof.Run.Stim
import HDLProof.Run.Backend

namespace HDLProof
namespace Run

open Compiler Compiler.Direct

structure Ctx where
  D       : DesignCert
  bind    : Bind
  stim    : Option Stim := none
  edges   : EdgeSpec := .all
  /-- the declared width of each input ordinal, `0 .. maxInput D - 1` -/
  inW     : Array Nat
  /-- `stim` as tables (`StimTab.of`), when there is one: the same inputs, built once -/
  stimTab : Option StimTab := none
  /-- one evaluation of the outputs per cycle (module header, step 5); the driver sets it only
  for a design `Compiler.Moore.isMoore` accepts -/
  moore   : Bool := false
  /-- `edges` as a table (`EdgeTab.of`), when there is one: the same edges, built once -/
  edgeTab : Option EdgeTab := none

/-- The context of a run that ends before cycle `lim`. -/
def Ctx.mk' (D : DesignCert) (bind : Bind) (stim : Option Stim) (edges : EdgeSpec) (lim : Nat) :
    Ctx :=
  { D, bind, stim, edges,
    inW := (Array.range (maxInput D)).map (inputWidth D),
    stimTab := stim.map (StimTab.of D),
    edgeTab := some (EdgeTab.of D edges lim) }

/-- The clocks that fire on cycle `k`: from the table when there is one, else `edgesAt`. -/
@[inline] def Ctx.edgesOn (ctx : Ctx) (k : Nat) : ClockEdges :=
  match ctx.edgeTab with
  | some t => t.at k
  | none => edgesAt ctx.D ctx.edges k

/-- A run's context gives `edgesAt`'s edges on every cycle. -/
theorem Ctx.edgesOn_mk' (D : DesignCert) (bind : Bind) (stim : Option Stim) (edges : EdgeSpec)
    (lim k : Nat) : (Ctx.mk' D bind stim edges lim).edgesOn k = edgesAt D edges k :=
  EdgeTab.at_of D edges lim k

#audit_axioms HDLProof.Run.Ctx.edgesOn_mk'

/-- The engine's state (`E.view s` is the design's), the host, the cycle. -/
structure LoopState (σ : Type) where
  s     : σ
  host  : HostState
  cycle : Nat

/-- One bus transfer, for the bus trace. -/
structure BusEvent where
  bus     : Nat
  arrival : Nat
  done    : Nat
  instr   : Bool
  addr    : Nat
  data    : Nat
  strb    : Nat
deriving Inhabited

def BusEvent.kind (e : BusEvent) : Char := if e.instr then 'I' else if e.strb != 0 then 'W' else 'R'

structure CycleOut (σ : Type) where
  next    : LoopState σ
  tick    : Tick
  outs    : Array BV
  events  : Array BusEvent := #[]
  status  : Option String := none
  applied : Bool := true
  /-- the engine's peeks and steps in the cycle -/
  peeks   : Nat := 0
  steps   : Nat := 0

@[inline] def outVal (outs : Array BV) (k : Nat) : Nat := (bv_uint (outs[k]?.getD (mk_bv 0 0))).toNat

/-- Set input `ord` to `v` at its declared width. -/
def setIn (ctx : Ctx) (i : RuntimeInput) (ord v : Nat) : RuntimeInput :=
  if ord < i.size then i.set! ord (mk_bv (ctx.inW[ord]?.getD 1) (v : Int)) else i

/-- The inputs before any bus answers: the stimulus (or zeros), the constants, the reset, and
every bus's `ready` and `rdata` at 0. -/
def Ctx.guess (ctx : Ctx) (k : Nat) : RuntimeInput := Id.run do
  let mut i : RuntimeInput := match ctx.stimTab, ctx.stim with
    | some t, _ => t.inputAt k
    | none, some st => inputAt ctx.D st k
    | none, none => ctx.inW.map fun w => mk_bv w 0
  for (o, v) in ctx.bind.consts do i := setIn ctx i o v
  if let some (o, act, n) := ctx.bind.reset then
    i := setIn ctx i o (if k < n then act else if act == 0 then 1 else 0)
  for b in ctx.bind.buses do
    i := setIn ctx i b.ready 0
    i := setIn ctx i b.rdata 0
  return i

def Ctx.inReset (ctx : Ctx) (k : Nat) : Bool :=
  match ctx.bind.reset with
  | some (_, _, n) => k < n
  | none => false

/-- The request bus `b` presents in `outs`: address, data, strobes, fetch. -/
def busFields (b : Bus) (outs : Array BV) : Nat × Nat × Nat × Bool :=
  let addr := outVal outs b.addr
  let wdata := (b.wdata.map (outVal outs)).getD 0
  let full := 2 ^ b.bytes - 1
  let strb := match b.wstrb, b.we with
    | some s, _ => outVal outs s % 2 ^ b.bytes
    | none, some w => if outVal outs w != 0 then full else 0
    | none, none => 0
  let instr := (b.instr.map (outVal outs · != 0)).getD false
  (addr, wdata, strb, instr)

/-- What the host does in a cycle, decided from the outputs before the edge: stop before the
edge, or apply `inputs` (the guess with the completed requests answered) and commit `done`. -/
inductive Plan where
  | stop (why : String) (h : HostState)
  | go (inputs : RuntimeInput) (h : HostState) (done : Array (Nat × Pending)) (events : Array BusEvent)

def plan (ctx : Ctx) (host : HostState) (k : Nat) (guess : RuntimeInput) (outs : Array BV) : Plan :=
  Id.run do
  if ctx.inReset k then return .go guess host #[] #[]
  if ctx.bind.stops.any (fun (o, v) => outVal outs o == v) then return .stop "stop-output" host
  -- the buses: new requests, protocol, breakpoints, completions
  let mut h := host
  let mut done : Array (Nat × Pending) := #[]
  for j in [0:ctx.bind.buses.size] do
    let b := ctx.bind.buses[j]!
    let valid := outVal outs b.valid != 0
    let (addr, wdata, strb, instr) := busFields b outs
    match h.pending[j]? |>.join with
    | some p =>
      unless valid && p.addr == addr && p.wdata == wdata && p.strb == strb && p.instr == instr do
        return .stop "protocol" h
    | none =>
      if valid then
        if instr && ctx.bind.breaks.contains addr then return .stop "breakpoint" h
        let (w, h') := h.drawWait b
        let p : Pending := { arrival := k, wait := w, addr, wdata, strb, instr }
        h := { h' with pending := h'.pending.set! j (some p),
                       stats := { h'.stats with waits := h'.stats.waits + w } }
    if let some p := h.pending[j]? |>.join then
      if k == p.arrival + p.wait then done := done.push (j, p)
  -- answer the completed requests
  let mut inputs := guess
  let mut events : Array BusEvent := #[]
  for (j, p) in done do
    let b := ctx.bind.buses[j]!
    let wa := p.addr - p.addr % b.bytes
    if let .none := ctx.bind.target wa b.bytes then return .stop "bus-error" h
    let rv := if p.strb != 0 then 0 else (h.read ctx.bind wa b.bytes).getD 0
    inputs := setIn ctx (setIn ctx inputs b.ready 1) b.rdata rv
    events := events.push { bus := j, arrival := p.arrival, done := k, instr := p.instr, addr := p.addr,
                            data := if p.strb != 0 then p.wdata else rv, strb := p.strb }
  return .go inputs h done events

/-- Commit the completed requests: writes, statistics, and the stop they cause. -/
def commit (ctx : Ctx) (h : HostState) (done : Array (Nat × Pending)) : HostState × Option String :=
  Id.run do
  let mut h := h
  let mut status : Option String := none
  for (j, p) in done do
    let b := ctx.bind.buses[j]!
    let wa := p.addr - p.addr % b.bytes
    h := { h with pending := h.pending.set! j none }
    if p.strb != 0 then
      let (h', stop) := h.write ctx.bind wa b.bytes p.wdata p.strb
      h := { h' with stats := { h'.stats with writes := h'.stats.writes + 1 } }
      if status.isNone then status := stop
    else if p.instr then h := { h with stats := { h.stats with fetches := h.stats.fetches + 1 } }
    else h := { h with stats := { h.stats with reads := h.stats.reads + 1 } }
    if !p.instr && ctx.bind.watches.contains wa && status.isNone then status := some "watchpoint"
  return (h, status)

/-- One cycle. `.error` only when the engine refuses (the run's status is then `refused`), with
the loop state as it was before the cycle (the engine hands its state back). `st` is taken apart
first, so the engine's state is used once on each path (module header). -/
def cycleStep {σ : Type} (ctx : Ctx) (E : Engine σ) (st : LoopState σ) :
    Except (String × LoopState σ) (CycleOut σ) :=
  match st with
  | ⟨q, host, k⟩ =>
    let e := ctx.edgesOn k
    let guess := ctx.guess k
    match E.peek? with
    | some pk =>
      match pk e guess q with
      | .error (err, q') => .error (err, ⟨q', host, k⟩)
      | .ok (og, q1) =>
        match plan ctx host k guess og with
        | .stop why h =>
          .ok { next := ⟨q1, h, k⟩, tick := { edges := e, input := guess }, outs := og,
                status := some why, applied := false, peeks := 1 }
        | .go inputs h done events =>
          if ctx.moore then
            -- a Moore design: the peek's outputs are the final inputs' too; one step
            match E.step e inputs q1 with
            | .error (err, q') => .error (err, ⟨q', host, k⟩)
            | .ok (o', q3) =>
              .ok { next := ⟨q3, (commit ctx h done).1, k + 1⟩,
                    tick := { edges := e, input := inputs }, outs := o', events,
                    status := (commit ctx h done).2, peeks := 1, steps := 1 }
          else
          -- compared once: the second peek and the count read it
          let same := inputs == guess
          match (if same then .ok (og, q1) else pk e inputs q1) with
          | .error (err, q') => .error (err, ⟨q', host, k⟩)
          | .ok (o, q2) =>
            let peeks := if same then 1 else 2
            if o == og then
              match E.step e inputs q2 with
              | .error (err, q') => .error (err, ⟨q', host, k⟩)
              | .ok (o', q3) =>
                .ok { next := ⟨q3, (commit ctx h done).1, k + 1⟩,
                      tick := { edges := e, input := inputs }, outs := o', events,
                      status := (commit ctx h done).2, peeks, steps := 1 }
            else
              .ok { next := ⟨q2, h, k⟩, tick := { edges := e, input := inputs }, outs := og,
                    status := some "mealy", applied := false, peeks }
    | none =>
      match E.step e guess q with
      | .error (err, q') => .error (err, ⟨q', host, k⟩)
      | .ok (og, qg) =>
        match plan ctx host k guess og with
        | .stop why h =>
          .ok { next := ⟨q, h, k⟩, tick := { edges := e, input := guess }, outs := og,
                status := some why, applied := false, steps := 1 }
        | .go inputs h done events =>
          -- the guess's step when no request completed, else a step on the final inputs
          let same := inputs == guess
          match (if same then .ok (og, qg) else E.step e inputs q) with
          | .error (err, q') => .error (err, ⟨q', host, k⟩)
          | .ok (o, q') =>
            let steps := if same then 1 else 2
            -- a Moore design's outputs are the guess's: no check
            if ctx.moore || o == og then
              .ok { next := ⟨q', (commit ctx h done).1, k + 1⟩,
                    tick := { edges := e, input := inputs }, outs := o, events,
                    status := (commit ctx h done).2, steps }
            else
              .ok { next := ⟨q, h, k⟩, tick := { edges := e, input := inputs }, outs := og,
                    status := some "mealy", applied := false, steps }

end Run
end HDLProof
