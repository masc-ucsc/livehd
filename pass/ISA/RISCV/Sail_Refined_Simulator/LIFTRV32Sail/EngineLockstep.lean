/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# Any two RISC-V engines, step by step

The lockstep harness of route 1, written once over the engine interface (`Engine.lean`): it runs
two engines `E₁` and `E₂` side by side on one program and compares their views (`RV32_Arch_Model`'s state
and the driver's tick count) after every step. It is an instance of LiveHD's one lockstep harness
(`Sim.lockstepLoop`, `formal/lean/LeanSemanticPrimitives/Sim/Engine_Lockstep.lean`) on the two engines
as core engines (`IsaEngine.toEngineCore`): this file gives its checker (`lockstepChecker`: what is
compared after a step, how two stops are reported) and its end (`finish`). `fast_lockstep` (`Fast_Engine/Lockstep.lean`,
`tests/fast_lockstep.lean`) is this harness on (`fast`, `arch`); `engine_lockstep`
(`tests/engine_lockstep.lean`) runs it on any pair. The Sail oracle's lockstep (`lift_lockstep`,
`Sail_Oracle/Lockstep.lean`, lake-only) is separate code with the same output format: it prints its
lines with the functions below.

Start: each engine's `load` of the image, HTIF at `tohost`. Steps: `run s 1` on each (`runStats s 1`
on `E₁`, whose counters it adds up). It stops when both report the program's end, at `max` steps,
or at the first difference.

Compared after every step (and after the start), the view of `E₁` against the view of `E₂`:
- pc and nextPC, the 32 stored registers (x0 included), the privilege;
- every CSR, `minstret_increment`, the HTIF state, and the driver's tick count;
- the bytes the step can write (the bytes of the instruction's store, `Fast_Engine.footprint` on `E₂`'s
  view before the step).
At the end, every byte of every store, and every byte of the image and of the first 64 KiB of RAM
that `E₁` changed from the start (`E₁` is the engine under test: its memory is read at all those
addresses, which is cheap for `fast` and slower for `arch`).

The step's pc, instruction and store bytes are taken from `E₂`'s view before the step, and kept as
plain values (`Pre`): no view is held across a step, so an engine that updates its state in place
(`fast`'s pages) still does.

**Output** (one format for every lockstep of route 1, `pass/ISA/formats/isa_engine.md`), one line
per program:
- `<name> SAME steps=<n> verdict=<v> minstret=<n>[ <c>=<n>]`: no difference; `<c>` is `E₁`'s first
  counter (`fast=` for `fast`: the steps on its fast path);
- `<name> UNSUPPORTED step=<n> pc=<pc> half=<h> (compressed; Arch models C at M4)[ <c>=<n>]`: both
  stopped at a step they do not model, every step before it the same (a compressed instruction before
  milestone M4's C slice; unreachable since, `engine_ne_unsupported`);
- `<name> DIFF step=<n> pc=<pc> insn=<word>`, then one line per differing field,
  `  <field> <E₁>=<value> <E₂>=<value>`, or `  mem[<addr>] <E₁>=<byte> <E₂>=<byte>`;
  `<name> DIFF step=0 (after the start)` and `<name> DIFF at the end (memory)` likewise.
Numbers are hexadecimal with `0x`: a pc, an address and a 32-bit word with 8 digits, a half-word with
4, a byte with 2, a field's value with as many as it needs.

**The control**, for any two engines (`control`): each perturbation of `E₁`'s view, from step 40 of
the `traps` self-test on, must be reported in its field; each broken copy of `E₁` (its counters, its
commit lines, its run) must be reported by the comparison of whole runs. `fast_lockstep`'s control
perturbs `Fast_Engine`'s state itself (`perturb`).

**Whole runs** (`runs`): the paths a driver takes, for both engines: `run`, `runStats` (the same run,
its counters adding up to the steps) and `logRun` (the same commit log on both engines).

**Self-modifying programs** (`smc`, milestone M5b): whole runs, as `runs`, of programs that rewrite an
instruction after it has run and then run it again (by SW, SH, SB, and by a SW from another page;
since M5c also by a store that itself runs inside a block, rewriting the loop's first instruction
or the instruction right after it), each checking its own result: an engine with a decode cache must
drop the old instruction.
-/
import HDLProof.Run.Image
import LeanSemanticPrimitives.Sim.Engine_Lockstep
import LIFTRV32Sail.Engine
import LIFT.Engine_Core_Instance
import LIFTRV32Sail.Sail_Oracle.Programs

namespace LIFTRV32Sail.EngineLockstep

open LIFT LIFTRV
open LIFTRV32Sail.Fast_Engine (hexW footprint)

/-! ## The compared fields -/

def privN : Priv → Nat
  | .user => 0 | .supervisor => 1 | .machine => 3

def optN : Option (BitVec 34) → Nat
  | none => 2 ^ 40
  | some b => b.toNat

/-- The compared fields of the reference state. -/
def fields : Array (String × (RefState → Nat)) := Id.run do
  let mut fs : Array (String × (RefState → Nat)) := #[
    ("pc", fun (a, _) => a.pc.toNat), ("nextPC", fun (a, _) => a.nextPC.toNat)]
  for i in [0:32] do
    fs := fs.push (s!"x{i}", fun (a, _) => (a.x ⟨i % 32, Nat.mod_lt _ (by decide)⟩).toNat)
  fs := fs ++ #[
    ("priv", fun (a, _) => privN a.priv),
    ("mstatus", fun (a, _) => a.csr.mstatus.toNat), ("misa", fun (a, _) => a.csr.misa.toNat),
    ("mie", fun (a, _) => a.csr.mie.toNat), ("mip", fun (a, _) => a.csr.mip.toNat),
    ("mtvec", fun (a, _) => a.csr.mtvec.toNat), ("mscratch", fun (a, _) => a.csr.mscratch.toNat),
    ("mepc", fun (a, _) => a.csr.mepc.toNat), ("mcause", fun (a, _) => a.csr.mcause.toNat),
    ("mtval", fun (a, _) => a.csr.mtval.toNat),
    ("mcountinhibit", fun (a, _) => a.csr.mcountinhibit.toNat),
    ("mcycle", fun (a, _) => a.csr.mcycle.toNat), ("minstret", fun (a, _) => a.csr.minstret.toNat),
    ("mtime", fun (a, _) => a.csr.mtime.toNat), ("mtimecmp", fun (a, _) => a.csr.mtimecmp.toNat),
    ("tselect", fun (a, _) => a.csr.tselect.toNat),
    ("minstret_increment", fun (a, _) => if a.minstret_increment then 1 else 0),
    ("htif_tohost_base", fun (a, _) => optN a.htif.tohost_base),
    ("htif_tohost", fun (a, _) => a.htif.tohost.toNat),
    ("htif_done", fun (a, _) => if a.htif.done then 1 else 0),
    ("htif_exit_code", fun (a, _) => a.htif.exit_code.toNat),
    ("htif_cmd_write", fun (a, _) => a.htif.cmd_write.toNat),
    ("htif_payload_writes", fun (a, _) => a.htif.payload_writes.toNat),
    ("insnCnt", fun (_, n) => n)]
  return fs

/-! ## The output lines (also `lift_lockstep`'s, `Sail_Oracle/Lockstep.lean`) -/

/-- ` <c>=<n>` for a counter, nothing without one. -/
def counterText : Option (String × Nat) → String
  | none => ""
  | some (c, n) => s!" {c}={n}"

/-- `<name> SAME steps=… verdict=… minstret=…[ <c>=<n>]` -/
def sameLine (name : String) (steps : Nat) (verdict : String) (minstret : Nat) (counter : Option (String × Nat)) :
    String :=
  s!"{name} SAME steps={steps} verdict={verdict} minstret={minstret}" ++ counterText counter

/-- `<name> UNSUPPORTED step=… pc=… half=… (compressed; Arch models C at M4)[ <c>=<n>]` -/
def unsupportedLine (name : String) (step pc half : Nat) (counter : Option (String × Nat)) : String :=
  s!"{name} UNSUPPORTED step={step} pc={hexW pc 8} half={hexW half 4} (compressed; Arch models C at M4)" ++
    counterText counter

/-- `<name> DIFF step=… pc=… insn=…` -/
def diffLine (name : String) (step pc : Nat) (insn : String) : String :=
  s!"{name} DIFF step={step} pc={hexW pc 8} insn={insn}"

/-- `  <field> <l₁>=<u> <l₂>=<v>` -/
def fieldLine (field l₁ : String) (u : Nat) (l₂ : String) (v : Nat) : String :=
  s!"  {field} {l₁}={hexW u 1} {l₂}={hexW v 1}"

/-- `  mem[<addr>] <l₁>=<u> <l₂>=<v>` -/
def memLine (addr : Nat) (l₁ : String) (u : Nat) (l₂ : String) (v : Nat) : String :=
  s!"  mem[{hexW addr 8}] {l₁}={hexW u 2} {l₂}={hexW v 2}"

/-- A fetch's result, for reports: the word, the half-word (16-bit), or the fault. -/
def fetchText : RV32_Arch_Model.FetchResult → String
  | .F_Base w => hexW w.toNat 8
  | .F_RVC h => s!"{hexW h.toNat 4} (16-bit)"
  | .F_Error _ x => s!"(fetch fault at {hexW x.toNat 8})"

/-- The instruction at `a`'s pc, for reports. -/
def insnText (a : RV32_Arch_Model.Machine) : String := fetchText (RV32_Arch_Model.fetch a)

/-- `PASS` or `FAIL(<code>)` once HTIF reported the end, else `RUNNING`. -/
def verdictOf (a : RV32_Arch_Model.Machine) : String :=
  if a.htif.done then (if a.htif.exit_code == 0 then "PASS" else s!"FAIL({a.htif.exit_code.toNat})")
  else "RUNNING"

/-- The fields that differ, as report lines labelled with the two engines' names. -/
def diffs (l₁ l₂ : String) (u v : RefState) : Array String := Id.run do
  let mut out := #[]
  for (name, g) in fields do
    let x := g u
    let y := g v
    if x != y then out := out.push (fieldLine name l₁ x l₂ y)
  return out

/-! ## The harness -/

/-- How a lockstep run ended. -/
structure Outcome where
  status   : String          -- SAME, DIFF, UNSUPPORTED
  line     : String
  details  : Array String := #[]
  verdict  : String := ""
  steps    : Nat := 0
  counters : Counters := #[]

/-- A counter of the run, 0 when the first engine has none of that name. -/
def Outcome.count (o : Outcome) (c : String) : Nat := ((o.counters.find? (·.1 == c)).map (·.2)).getD 0

/-- What the report of a step needs from the state before it, as plain values: its pc, its fetch,
and the addresses its store can write. -/
structure Pre where
  pc    : Nat
  fetch : RV32_Arch_Model.FetchResult
  fp    : List Nat

def preOf (a : RV32_Arch_Model.Machine) : Pre := { pc := a.pc.toNat, fetch := RV32_Arch_Model.fetch a, fp := footprint a }

/-- `  <E₁> stepped, <E₂> stopped (unsupported)` and the like: two engines that stopped differently. -/
def stopText : Stop → String
  | .fuel => "stepped"
  | .done => "stopped (done)"
  | .unsupported => "stopped (unsupported)"

/-- The view `E₁` is compared with: perturbed from step `k` on, for the control. -/
def viewAt (pv : Option (Nat × (RefState → RefState))) (i : Nat) (v : RefState) : RefState :=
  match pv with
  | some (k, f) => if i ≥ k then f v else v
  | none => v

/-- The end of a run that had no difference: every store's bytes and the bytes `E₁` changed. -/
def finish {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (init : LIFT.Mem)
    (addrs : Array Nat) (pv : Option (Nat × (RefState → RefState))) (i : Nat) (s₁ : σ₁) (s₂ : σ₂)
    (steps : Nat) (cs : Counters) (touched : Array Nat) : Outcome := Id.run do
  let v₁ := viewAt pv i (E₁.view s₁)
  let v₂ := E₂.view s₂
  let mut d := #[]
  let changed := addrs.filter fun addr => v₁.1.mem addr != init addr
  for addr in touched ++ changed do
    let u := (v₁.1.mem addr).toNat
    let v := (v₂.1.mem addr).toNat
    if u != v && d.size < 20 then d := d.push (memLine addr E₁.name u E₂.name v)
  if !d.isEmpty then
    return { status := "DIFF", line := s!"{name} DIFF at the end (memory)", details := d }
  let vd := verdictOf v₂.1
  return { status := "SAME", verdict := vd, steps, counters := cs,
           line := sameLine name steps vd v₂.1.csr.minstret.toNat cs[0]? }

/-- What the harness keeps from one step to the next, as plain values: what the report of the next
step needs (`Pre`, from `E₂`'s view after this step), the steps so far, `E₁`'s counters so far, and the
addresses the stores wrote. -/
structure Carry where
  pre      : Pre
  steps    : Nat
  counters : Counters
  touched  : Array Nat

/-- How a core step ended, as `run s 1`'s stop: `fuel` when it stepped. -/
def stopOf {σ : Type} : Except (Stop × σ) (Unit × σ) → Stop
  | .ok _ => .fuel
  | .error (st, _) => st

/-- The harness's checker (`Sim.Lockstep_Checker`). After a step of both: `E₁`'s state changed by
`perturb` and its view by `pv` (the controls), then the views compared field by field and at the bytes
the step's store can write (`Pre`). Two stops: both at the program's end, the run's end (`finish`);
both at a step they do not model, `UNSUPPORTED`; otherwise a `DIFF` naming how each stopped. -/
def lockstepChecker {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (init : LIFT.Mem)
    (addrs : Array Nat) (perturb : Option (Nat × (σ₁ → σ₁))) (pv : Option (Nat × (RefState → RefState))) :
    Sim.Lockstep_Checker Unit Stop σ₁ Unit Stop σ₂ Carry Outcome where
  stepped i c _ s₁' k _ s₂' :=
    let s₁ := match perturb with
      | some (j, f) => if i + 1 == j then f s₁' else s₁'
      | none => s₁'
    let cs := addCounters c.counters k
    let v₁ := viewAt pv (i + 1) (E₁.view s₁)
    let v₂ := E₂.view s₂'
    let d := c.pre.fp.foldl (init := diffs E₁.name E₂.name v₁ v₂) fun d addr =>
      let u := (v₁.1.mem addr).toNat
      let v := (v₂.1.mem addr).toNat
      if u != v then d.push (memLine addr E₁.name u E₂.name v) else d
    if d.isEmpty then
      .ok (s₁, s₂', { pre := preOf v₂.1, steps := c.steps + 1, counters := cs,
                      touched := c.touched ++ c.pre.fp.toArray })
    else
      .error { status := "DIFF", line := diffLine name (i + 1) c.pre.pc (fetchText c.pre.fetch), details := d }
  stopped i c r₁ r₂ :=
    match r₁, r₂ with
    | .error (.done, s₁'), .error (.done, s₂') =>
      finish E₁ E₂ name init addrs pv i s₁' s₂' c.steps c.counters c.touched
    | .error (.unsupported, _), .error (.unsupported, _) =>
      let h := match c.pre.fetch with | .F_RVC h => h.toNat | _ => 0
      { status := "UNSUPPORTED", steps := c.steps, counters := c.counters,
        line := unsupportedLine name (i + 1) c.pre.pc h c.counters[0]? }
    | a, b =>
      { status := "DIFF", line := diffLine name (i + 1) c.pre.pc (fetchText c.pre.fetch),
        details := #[s!"  {E₁.name.capitalize} {stopText (stopOf a)}, {E₂.name.capitalize} {stopText (stopOf b)}"] }

/-- Run `E₁` from `s₁` and `E₂` from `s₂` in lockstep (`Sim.lockstepLoop` with `lockstepChecker`), for at
most `maxSteps` steps. `init` is the start memory, `addrs` the addresses compared at the end where `E₁` changed them. `perturb` changes
`E₁`'s state after the given step; `pv` perturbs `E₁`'s view from the given step on (the controls). -/
def run {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (s₁ : σ₁) (s₂ : σ₂) (init : LIFT.Mem)
    (addrs : Array Nat) (maxSteps : Nat) (perturb : Option (Nat × (σ₁ → σ₁)) := none)
    (pv : Option (Nat × (RefState → RefState)) := none) : Outcome :=
  let ((s₁, _, _), cs) := E₁.runStats s₁ 0
  let v₂ := E₂.view s₂
  let d0 := diffs E₁.name E₂.name (viewAt pv 0 (E₁.view s₁)) v₂
  if !d0.isEmpty then
    { status := "DIFF", line := s!"{name} DIFF step=0 (after the start)", details := d0 }
  else
    Sim.lockstepLoop E₁.toEngineCore E₂.toEngineCore (lockstepChecker E₁ E₂ name init addrs perturb pv)
      (fun _ => ()) (fun i c s₁ s₂ => finish E₁ E₂ name init addrs pv i s₁ s₂ c.steps c.counters c.touched)
      maxSteps 0 s₁ s₂ { pre := preOf v₂.1, steps := 0, counters := cs, touched := #[] }

/-- The addresses compared at the end: an image's bytes, and the first 64 KiB of RAM. -/
def imageAddrs (img : HDLProof.Run.Image) : Array Nat := Id.run do
  let mut out := #[]
  for k in [0:65536] do out := out.push (0x80000000 + k)
  for seg in img.segments do
    for k in [0:seg.memsz] do out := out.push (seg.addr + k)
  return out

/-- An engine's start state, each call a new one (not inlined: two engines' states are never shared). -/
@[noinline] def loadIO {σ : Type} (E : Engine σ) (img : HDLProof.Run.Image) (tohost : Option Nat) : IO σ :=
  pure (E.load img tohost)

/-- The start memory, from pages of its own. -/
@[noinline] def pagesIO (img : HDLProof.Run.Image) : IO Fast_Engine.Pages := pure (Fast_Engine.pagesOf img)

/-- `run` on an image, with HTIF at `tohost` when given. -/
def runImage {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (img : HDLProof.Run.Image)
    (tohost : Option Nat) (maxSteps : Nat) (perturb : Option (Nat × (σ₁ → σ₁)) := none)
    (pv : Option (Nat × (RefState → RefState)) := none) : IO Outcome := do
  let s₁ ← loadIO E₁ img tohost
  let s₂ ← loadIO E₂ img tohost
  let p ← pagesIO img
  pure (run E₁ E₂ name s₁ s₂ (Fast_Engine.viewMem p) (imageAddrs img) maxSteps perturb pv)

def report (o : Outcome) : IO Unit := do
  IO.println o.line
  for l in o.details do IO.println l

/-! ## Programs: self-tests, random programs, an ELF -/

/-- `<E₁> against <E₂>` -/
def pairText {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : String := s!"{E₁.name} against {E₂.name}"

def selftest {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : IO UInt32 := do
  let mut bad := 0
  for (name, prog, want) in LIFTRV32Sail.Programs.selftests do
    let img := HDLProof.Run.imageOfBin prog 0x80000000
    let o ← runImage E₁ E₂ name img (some LIFTRV32Sail.Programs.tohostAt) 100000
    report o
    unless o.status == "SAME" && o.verdict == want do
      if o.status == "SAME" then IO.println s!"  (expected verdict {want})"
      bad := bad + 1
  let n := LIFTRV32Sail.Programs.selftests.length
  if bad == 0 then
    IO.println s!"PASS engine_lockstep_selftest: {pairText E₁ E₂}: {n} programs, the same at every step, verdicts as expected"
    return 0
  IO.println s!"FAIL engine_lockstep_selftest: {pairText E₁ E₂}: {bad} of {n} programs"
  return 1

def random {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (count steps seed body : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut unsup := 0
  let mut total := 0
  let mut cs : Counters := #[]
  for k in [0:count] do
    let sd := seed + k
    let prog := LIFTRV32Sail.Programs.randomProgram sd body
    let img := HDLProof.Run.imageOfBin prog LIFTRV32Sail.Programs.rpBase
    let o ← runImage E₁ E₂ s!"random seed={sd}" img (some LIFTRV32Sail.Programs.rpTohost) steps
    report o
    match o.status with
    | "SAME" => total := total + o.steps; cs := addCounters cs o.counters
    | "UNSUPPORTED" => unsup := unsup + 1
    | _ => bad := bad + 1
  if bad == 0 && unsup == 0 then
    let ct := ", ".intercalate (cs.toList.map fun (c, n) => s!"{c} {n}")
    IO.println s!"PASS engine_lockstep_random: {pairText E₁ E₂}: {count} programs (seeds {seed}..{seed + count - 1}, {body} body instructions, at most {steps} steps), {total} steps ({E₁.name}'s counters: {ct}), all the same"
    return 0
  IO.println s!"FAIL engine_lockstep_random: {pairText E₁ E₂}: {bad} differences, {unsup} unsupported, of {count}"
  return 1

/-- Perturbations of a view: a name, the start of the line that must report it, the change. -/
def viewPerturbations : List (String × String × (RefState → RefState)) := [
  ("x12", "  x12 ", fun (a, c) => ({ a with x := fun j => if j.val = 12 then a.x j + 1#32 else a.x j }, c)),
  ("x0 (stored)", "  x0 ", fun (a, c) => ({ a with x := fun j => if j.val = 0 then 7#32 else a.x j }, c)),
  ("mstatus", "  mstatus ", fun (a, c) => (a.setCsr { a.csr with mstatus := a.csr.mstatus ^^^ 0x80#64 }, c)),
  ("mip", "  mip ", fun (a, c) => (a.setCsr { a.csr with mip := a.csr.mip ^^^ 0x8#32 }, c)),
  ("minstret", "  minstret ", fun (a, c) => (a.setCsr { a.csr with minstret := a.csr.minstret + 1#64 }, c)),
  ("priv", "  priv ", fun (a, c) => ({ a with priv := .user }, c)),
  ("htif", "  htif_payload_writes ", fun (a, c) => ({ a with htif := { a.htif with payload_writes := 5#4 } }, c)),
  ("tick count", "  insnCnt ", fun (a, c) => (a, 1 - c)),
  ("memory", "  mem[0x80003000] ", fun (a, c) => ({ a with mem := a.mem.write 0x80003000 0x5A#8 }, c))]

/-! ## Whole runs: the paths a driver takes -/

/-- The commit log of a run of at most `n` steps, how it ended, and its counters. -/
def logLines {σ : Type} (E : Engine σ) (s : σ) (n : Nat) : IO (Array String × (σ × Stop × Nat) × Counters) := do
  let buf ← IO.mkRef (#[] : Array String)
  let r ← E.logRun (fun l => buf.modify (·.push l)) s n
  return (← buf.get, r)

/-- A whole run of each engine on one program, by each path a driver takes: `run`, `runStats` and
`logRun`. Each path ends in the same fields, with the same stop reason and steps left, on both
engines; the counters add up to the steps; the commit logs are the same text. -/
def wholeRun {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (img : HDLProof.Run.Image)
    (tohost : Option Nat) (maxSteps : Nat) : IO Outcome := do
  let (q₁, st₁, l₁) := E₁.run (← loadIO E₁ img tohost) maxSteps
  let (q₂, st₂, l₂) := E₂.run (← loadIO E₂ img tohost) maxSteps
  let ((p₁, sp₁, lp₁), c₁) := E₁.runStats (← loadIO E₁ img tohost) maxSteps
  let ((p₂, sp₂, lp₂), c₂) := E₂.runStats (← loadIO E₂ img tohost) maxSteps
  let (log₁, (g₁, sg₁, lg₁), cg₁) ← logLines E₁ (← loadIO E₁ img tohost) maxSteps
  let (log₂, (g₂, sg₂, lg₂), cg₂) ← logLines E₂ (← loadIO E₂ img tohost) maxSteps
  let v₁ := E₁.view q₁
  let v₂ := E₂.view q₂
  let mut d := diffs E₁.name E₂.name v₁ v₂
  let stop (st : Stop) (l : Nat) : String := s!"{repr st} left={l}"
  let n₁ := E₁.name
  let n₂ := E₂.name
  if st₁ != st₂ || l₁ != l₂ then d := d.push s!"  run: {n₁} {stop st₁ l₁}, {n₂} {stop st₂ l₂}"
  -- the counting run is the run
  d := d ++ diffs s!"{n₁}.run" s!"{n₁}.runStats" v₁ (E₁.view p₁)
  d := d ++ diffs s!"{n₂}.run" s!"{n₂}.runStats" v₂ (E₂.view p₂)
  if sp₁ != st₁ || lp₁ != l₁ then d := d.push s!"  runStats: {n₁} {stop sp₁ lp₁}, run {stop st₁ l₁}"
  if sp₂ != st₂ || lp₂ != l₂ then d := d.push s!"  runStats: {n₂} {stop sp₂ lp₂}, run {stop st₂ l₂}"
  let steps := maxSteps - l₁
  for (n, c) in [(n₁, c₁), (n₂, c₂)] do
    let sum := c.foldl (fun t (_, k) => t + k) 0
    if sum != maxSteps - (if n == n₁ then lp₁ else lp₂) then
      d := d.push s!"  counters: {n} {c.toList} add up to {sum}, not the steps run"
  -- the logging run is the run, and its log the same on both
  d := d ++ diffs s!"{n₁}.run" s!"{n₁}.logRun" v₁ (E₁.view g₁)
  d := d ++ diffs s!"{n₂}.run" s!"{n₂}.logRun" v₂ (E₂.view g₂)
  if sg₁ != st₁ || lg₁ != l₁ then d := d.push s!"  logRun: {n₁} {stop sg₁ lg₁}, run {stop st₁ l₁}"
  if sg₂ != st₂ || lg₂ != l₂ then d := d.push s!"  logRun: {n₂} {stop sg₂ lg₂}, run {stop st₂ l₂}"
  if cg₁ != c₁ then d := d.push s!"  logRun's counters: {n₁} {cg₁.toList}, runStats {c₁.toList}"
  if cg₂ != c₂ then d := d.push s!"  logRun's counters: {n₂} {cg₂.toList}, runStats {c₂.toList}"
  if log₁ != log₂ then
    let k := (List.range (min log₁.size log₂.size)).find? (fun k => log₁[k]! != log₂[k]!) |>.getD (min log₁.size log₂.size)
    d := d.push s!"  commit log: {n₁} {log₁.size} lines, {n₂} {log₂.size} lines, first difference at line {k + 1}"
    d := d.push s!"    {n₁}: {log₁[k]?.getD "(end)"}"
    d := d.push s!"    {n₂}: {log₂[k]?.getD "(end)"}"
  if !d.isEmpty then
    return { status := "DIFF", line := s!"{name} DIFF (whole runs)", details := d }
  let vd := match st₁ with
    | .unsupported => s!"UNSUPPORTED(pc={hexW v₁.1.pc.toNat 8})"
    | _ => verdictOf v₁.1
  return { status := "SAME", verdict := vd, steps, counters := c₁,
           line := s!"{name} SAME steps={steps} verdict={vd} minstret={v₁.1.csr.minstret.toNat} log={log₁.size}" }

/-- Whole runs on the self-tests and `count` random programs. -/
def runs {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (count steps seed body : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut n := 0
  for (name, prog, _) in LIFTRV32Sail.Programs.selftests do
    let o ← wholeRun E₁ E₂ name (HDLProof.Run.imageOfBin prog 0x80000000) (some LIFTRV32Sail.Programs.tohostAt) 100000
    report o
    n := n + 1
    if o.status != "SAME" then bad := bad + 1
  for k in [0:count] do
    let sd := seed + k
    let img := HDLProof.Run.imageOfBin (LIFTRV32Sail.Programs.randomProgram sd body) LIFTRV32Sail.Programs.rpBase
    let o ← wholeRun E₁ E₂ s!"random seed={sd}" img (some LIFTRV32Sail.Programs.rpTohost) steps
    report o
    n := n + 1
    if o.status != "SAME" then bad := bad + 1
  if bad == 0 then
    IO.println s!"PASS engine_lockstep_runs: {pairText E₁ E₂}: {n} programs ({LIFTRV32Sail.Programs.selftests.length} self-tests, {count} random), run, runStats and logRun end the same on both, counters add up to the steps, commit logs the same"
    return 0
  IO.println s!"FAIL engine_lockstep_runs: {pairText E₁ E₂}: {bad} of {n} programs"
  return 1

/-! ## Checkpoints (milestone M6: `lift-ckpt v1`) -/

/-- A run of `E₁` on one program cut after `k` steps, for each `k` of 1, half and all but one of the steps
`E₁`'s whole run takes: saved by `E₁` (`save?`), restored by `E₂` (`restore?`) and run on by `E₂` with the
fuel left. Each must end as `E₁`'s whole run ends (the same fields, stop reason and steps left); the
restored state saved by `E₂` must be the same bytes; and the checkpoint with its last byte cut off must be
refused. An engine without checkpoints (`arch`) is refused here. -/
def ckptRun {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (img : HDLProof.Run.Image)
    (tohost : Option Nat) (maxSteps : Nat) : IO Outcome := do
  match E₁.save?, E₂.restore?, E₂.save? with
  | some sv₁, some rs₂, some sv₂ =>
    let (q, st, l) := E₁.run (← loadIO E₁ img tohost) maxSteps
    let v := E₁.view q
    let total := maxSteps - l
    let mut d := #[]
    let cuts := ([1, total / 2, total - 1].filter (fun k => 0 < k && k < total)).eraseDups
    for k in cuts do
      let (a, _, la) := E₁.run (← loadIO E₁ img tohost) k
      let bytes := sv₁ a
      match rs₂ bytes with
      | .error e => d := d.push s!"  cut at {k}: {E₂.name} refused {E₁.name}'s checkpoint: {e}"
      | .ok b =>
        if (sv₂ b).data != bytes.data then d := d.push s!"  cut at {k}: the restored state, saved again, is other bytes"
        let (q', st', l') := E₂.run b (maxSteps - (k - la))
        d := d ++ diffs s!"{E₁.name}" s!"cut@{k}+{E₂.name}" v (E₂.view q')
        if st' != st || l' != l then
          d := d.push s!"  cut at {k}: the resumed run {repr st'} left={l'}, the whole run {repr st} left={l}"
      match rs₂ (bytes.extract 0 (bytes.size - 1)) with
      | .ok _ => d := d.push s!"  cut at {k}: the checkpoint without its last byte was restored"
      | .error _ => pure ()
    if !d.isEmpty then
      return { status := "DIFF", line := s!"{name} DIFF (checkpoints)", details := d }
    return { status := "SAME", verdict := verdictOf v.1, steps := total,
             line := s!"{name} SAME steps={total} verdict={verdictOf v.1} minstret={v.1.csr.minstret.toNat} cuts={cuts.length}" }
  | _, _, _ => return { status := "NOCKPT", line := s!"{name} REFUSED: {E₁.name} or {E₂.name} has no checkpoints" }

/-- Checkpoints on the self-tests and `count` random programs (`ckptRun`). -/
def ckpt {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (count steps seed body : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut n := 0
  for (name, prog, _) in LIFTRV32Sail.Programs.selftests do
    let o ← ckptRun E₁ E₂ name (HDLProof.Run.imageOfBin prog 0x80000000) (some LIFTRV32Sail.Programs.tohostAt) 100000
    report o
    n := n + 1
    if o.status != "SAME" then bad := bad + 1
  for k in [0:count] do
    let sd := seed + k
    let img := HDLProof.Run.imageOfBin (LIFTRV32Sail.Programs.randomProgram sd body) LIFTRV32Sail.Programs.rpBase
    let o ← ckptRun E₁ E₂ s!"random seed={sd}" img (some LIFTRV32Sail.Programs.rpTohost) steps
    report o
    n := n + 1
    if o.status != "SAME" then bad := bad + 1
  if bad == 0 then
    IO.println s!"PASS engine_lockstep_ckpt: {pairText E₁ E₂}: {n} programs ({LIFTRV32Sail.Programs.selftests.length} self-tests, {count} random), each cut after 1, half and all but one of its steps, saved by {E₁.name}, restored and run on by {E₂.name}: the whole run's end, the same bytes saved again, a checkpoint one byte short refused"
    return 0
  IO.println s!"FAIL engine_lockstep_ckpt: {pairText E₁ E₂}: {bad} of {n} programs"
  return 1

/-! ## Self-modifying programs (milestone M5b: the engine `cached`) -/

section Smc
open LIFTRV32Sail.Programs LIFTRV32Sail.Asm

/-- The number of words of an assembler list (labels take none). -/
def itemWords (items : List Item) : Nat :=
  items.foldl (fun n it => match it with | .lbl _ => n | _ => n + 1) 0

/-- A program that runs the word at `patch` (`addi a0, a0, 1`) 3 times, rewrites it with `store`
(which may use t0 = the address of `patch`), runs it 2 more times, and checks that `a0` is `want`. -/
def smcProgram (store : List Item) (want : Int) : ByteArray := assemble 0x80000000 <|
  li gp 1 ++ li a0 0 ++ li s2 0 ++ li s1 3 ++
  [lbl "loop", lbl "patch", W (addi a0 a0 1), W (addi s1 s1 (-1)), br (bne s1 0) "loop",
   br (bne s2 0) "check"] ++
  la t0 "patch" ++ store ++ li s2 1 ++ li s1 2 ++ [j "loop", lbl "check"] ++
  expect a0 want ++ [j "pass"] ++ passFail

/-- The same with the loop on the page at 0x80002000, rewritten by a SW on the first page. -/
def smcFar : ByteArray :=
  let pre := li gp 1 ++ li a0 0 ++ li s1 3 ++ [br (jal 1) "far"] ++
    la t0 "patch" ++ li t1 0x01050513 ++ [W (sw t1 t0 0)] ++ li s1 2 ++ [br (jal 1) "far"] ++
    expect a0 35 ++ [j "pass"] ++ passFail
  assemble 0x80000000 <| pre ++ List.replicate (2048 - itemWords pre) (W 0) ++
    [lbl "far", lbl "patch", W (addi a0 a0 1), W (addi s1 s1 (-1)), br (bne s1 0) "patch", W (jalr 0 1 0)]

/-- A store that runs inside a block and rewrites a word a block runs (milestone M5c: the engine
`block`, whose blocks read the decode cache): the loop `patch: addi a0, a0, k; add t1, t1, t3;
sw t1, 0(t0); addi s1, s1, -1; bne s1, x0, patch` (`t0` = the address of `patch`, `t3` = 1 << 20, so
each store writes the next `addi` with `k + 1`) runs 4 times: `a0 = 1 + 2 + 3 + 4 = 10`. From the
second time on the store is cached, so a block runs it, and the next time round `patch` must be the
new word. With `next`, the store rewrites the instruction right after it in the same block
(`loop: add t1, t1, t3; sw t1, 0(t0); patch: addi a0, a0, k; …; bne s1, x0, loop`): `a0 = 2 + 3 + 4 + 5 = 14`. -/
def smcBlock (next : Bool) : ByteArray := assemble 0x80000000 <|
  li gp 1 ++ li a0 0 ++ li s1 4 ++ li t1 0x00150513 ++ li t3 0x100000 ++ la t0 "patch" ++
  (if next then
    [lbl "loop", W (add t1 t1 t3), W (sw t1 t0 0), lbl "patch", W (addi a0 a0 1), W (addi s1 s1 (-1)),
     br (bne s1 0) "loop"]
  else
    [lbl "patch", W (addi a0 a0 1), W (add t1 t1 t3), W (sw t1 t0 0), W (addi s1 s1 (-1)),
     br (bne s1 0) "patch"]) ++
  expect a0 (if next then 14 else 10) ++ [j "pass"] ++ passFail

/-- The self-modifying programs: an instruction that has run (so a decode cache holds it) is rewritten
by a store and run again; each program checks its own result (a cache that kept the old instruction
ends with `a0 = 5`, and the program's verdict is FAIL(1)). `smc_sw`: SW of `addi a0, a0, 16` (`a0 = 35`);
`smc_sh`: SH of 0x0025 into the upper half (`addi a0, a0, 2`, `a0 = 7`); `smc_sb`: SB of 0x01 into the top
byte (`addi a0, a0, 17`, `a0 = 37`); `smc_far`: the loop on another page, rewritten by a SW from the
first page (`a0 = 35`); `smc_block_loop` and `smc_block_next` (milestone M5c, `smcBlock`): the
rewriting store runs again and again, so from its second run on a block runs it (`a0 = 10`, `a0 = 14`).
Code at 0x80000000, `tohost` at 0x80001000. -/
def smcPrograms : List (String × ByteArray) :=
  [("smc_sw", smcProgram (li t1 0x01050513 ++ [W (sw t1 t0 0)]) 35),
   ("smc_sh", smcProgram (li t1 0x0025 ++ [W (sh t1 t0 2)]) 7),
   ("smc_sb", smcProgram (li t1 1 ++ [W (sb t1 t0 3)]) 37),
   ("smc_far", smcFar), ("smc_block_loop", smcBlock false), ("smc_block_next", smcBlock true)]

end Smc

/-- Whole runs (`wholeRun`) on the self-modifying programs: the same on both engines, and each
program's own check passes (verdict PASS). -/
def smc {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : IO UInt32 := do
  let mut bad := 0
  for (name, prog) in smcPrograms do
    let o ← wholeRun E₁ E₂ name (HDLProof.Run.imageOfBin prog 0x80000000) (some LIFTRV32Sail.Programs.tohostAt) 100000
    report o
    if o.status != "SAME" || o.verdict != "PASS" then bad := bad + 1
  if bad == 0 then
    IO.println s!"PASS engine_lockstep_smc: {pairText E₁ E₂}: {smcPrograms.length} self-modifying programs (an instruction rewritten by SW, SH, SB, by a SW from another page, and by a SW that runs inside a block, after it ran), run, runStats and logRun end the same on both, each program's check passes"
    return 0
  IO.println s!"FAIL engine_lockstep_smc: {pairText E₁ E₂}: {bad} of {smcPrograms.length} programs"
  return 1

/-- Broken copies of an engine, for the control of whole runs: a name, the start of the line that
must report it, the copy (its counters one too many, its commit lines changed, its run one step
short). -/
def brokenPaths {σ : Type} (E : Engine σ) : List (String × String × Engine σ) := [
  ("counters", "  counters: ",
    { E with runStats := fun s n => let r := E.runStats s n; (r.1, r.2.map fun (k, v) => (k, v + 1)) }),
  ("commit log", "  commit log: ", { E with commitLine := fun s s' => (E.commitLine s s').map (· ++ " ") }),
  ("run", "  run: ", { E with run := fun s n => E.run s (n - 1) })]

/-- The harness's control, for any two engines: each perturbation of `E₁`'s view, from step 40 of
the `traps` self-test on, must be reported in its field (the memory byte, which no instruction
touches, only at the end); and each broken copy of `E₁` (`brokenPaths`) must be reported by the
comparison of whole runs. -/
def control {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : IO UInt32 := do
  let img := HDLProof.Run.imageOfBin LIFTRV32Sail.Programs.traps 0x80000000
  let th := some LIFTRV32Sail.Programs.tohostAt
  let mut bad := 0
  for (name, want, f) in viewPerturbations do
    let o ← runImage E₁ E₂ s!"control {name}" img th 100000 none (some (40, f))
    if o.status == "DIFF" && o.details.any (·.startsWith want) then
      IO.println s!"caught {name}: {o.line}"
    else
      bad := bad + 1
      IO.println s!"MISSED {name}: {o.line}"
  for (name, want, B) in brokenPaths E₁ do
    let o ← wholeRun B E₂ s!"control {name}" img th 100000
    if o.status == "DIFF" && o.details.any (·.startsWith want) then
      IO.println s!"caught {name}: {o.line}"
    else
      bad := bad + 1
      IO.println s!"MISSED {name}: {o.line}"
  let n := viewPerturbations.length
  let k := (brokenPaths E₁).length
  if bad == 0 then
    IO.println s!"PASS engine_lockstep_control: {pairText E₁ E₂}: {n} perturbations of {E₁.name}'s view and {k} broken copies of {E₁.name}, each reported"
    return 0
  IO.println s!"FAIL engine_lockstep_control: {pairText E₁ E₂}: {bad} of {n + k} perturbations not reported"
  return 1

end LIFTRV32Sail.EngineLockstep
