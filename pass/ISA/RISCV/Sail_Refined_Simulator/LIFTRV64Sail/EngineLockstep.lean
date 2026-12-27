/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# Any two RV64 engines, step by step

The lockstep harness of route 1 on RV64, written once over the engine interface (`Engine.lean`), as RV32's
`LIFTRV32Sail/EngineLockstep.lean` is: it runs two engines `E₁` and `E₂` side by side on one program and compares their
views (the RV64 `RV64_Arch_Model`'s state and the driver's tick count) after every step. It is an instance of LiveHD's one
lockstep harness (`Sim.lockstepLoop`, `formal/lean/LeanSemanticPrimitives/Sim/Engine_Lockstep.lean`) on the two
engines as core engines (`IsaEngine.toEngineCore`): this file gives its checker (`lockstepChecker`) and its end
(`finish`). `rv64_engine_lockstep` (`tests/rv64_engine_lockstep.lean`) runs it on any pair.

Start: each engine's `load` of the image, HTIF at `tohost`. Steps: `run s 1` on each (`runStats s 1` on `E₁`, whose
counters it adds up). It stops when both report the program's end, at `max` steps, or at the first difference.

Compared after every step (and after the start), the view of `E₁` against the view of `E₂`:
- pc and nextPC, the 32 stored registers (x0 included), the privilege;
- every CSR, `minstret_increment`, the reservation (`res_valid`, `res_addr`), each of the 64 entries of Sail's TLB
  (`tlb[i]`, the entry's fields packed into one number, 0 for an empty slot), the core profile's settings, the HTIF
  state, and the driver's tick count;
- the bytes the step can write: the bytes of the instruction's store, SC or AMO at its physical address
  (`Fast_Engine.footOf`, the runner's fold's footprint, on `E₂`'s view before the step, for the instruction there).
At the end, every byte of every store, and every byte of the image and of the first 64 KiB of RAM that `E₁` changed
from the start (`E₁` is the engine under test: its memory is read at all those addresses).

The step's pc, instruction and store bytes are taken from `E₂`'s view before the step, and kept as plain values
(`Pre`): no view is held across a step, so an engine that updates its state in place (`fast`'s pages) still does.

**Output**: the format of RV32's lockstep (`pass/ISA/formats/isa_engine.md`, "The lockstep lines"), with RV64's
widths: a pc with 16 hexadecimal digits, a physical address with at least 8; one line per program, `SAME`, or `DIFF`
with one line per differing field, `  <field> <E₁>=<value> <E₂>=<value>` or `  mem[<addr>] <E₁>=<byte> <E₂>=<byte>`.
No RV64 engine stops at a step it does not model (`RV64_Arch_Model.driverStep` is total); a run where both do would print
`UNSUPPORTED`.

**The control**, for any two engines (`control`): each perturbation of `E₁`'s view (pc, a register, x0's stored
value, three CSRs, the privilege, a TLB entry, the reservation, the profile, HTIF, the tick count, a memory byte),
from step 40 of the `sv39` self-test on, must be reported in its field; each broken copy of `E₁` must be reported:
its counters, its commit lines and its run one step short by the comparison of whole runs (`brokenPaths`), and the
copies that break an RV64 detail (`brokenFast`, `brokenArch`: the ADDW arm's result zero-extended instead of
sign-extended, the TLB kept across SFENCE.VMA, and on `Fast_Engine`'s state the superpage's leaf PTE refreshed
after a store changed it) step by step, in the field they break.

**Whole runs** (`runs`): the paths a driver takes, for both engines: `run`, `runStats` (the same run, its counters
adding up to the steps) and `logRun` (the same commit log on both engines).

**Self-modifying programs** (`smc`): whole runs, as `runs`, of programs that rewrite an instruction after it has run
and then run it again, each checking its own result: an engine with a decode cache must drop the old instruction,
also when one SD rewrites two instructions and when the store goes through another virtual page mapped to the code.
-/
import HDLProof.Run.Image
import LeanSemanticPrimitives.Sim.Engine_Lockstep
import LIFTRV64Sail.Engine
import LIFT.Engine_Core_Instance
import LIFTRV64Sail.Sail_Oracle.Programs

namespace LIFTRV64Sail.EngineLockstep

open LIFT LIFTRV
open LIFTRV64Sail.Run (hexW)

/-! ## The compared fields -/

def privN : Priv → Nat
  | .user => 0 | .supervisor => 1 | .machine => 3

def optN : Option (BitVec 64) → Nat
  | none => 2 ^ 64
  | some b => b.toNat

/-- A TLB slot as one number: 0 when empty, else a leading 1 and the entry's fields (ASID, global, VPN, level mask,
PPN, PTE, PTE address). -/
def tlbN : Option RV64_Arch_Model.TLB_Entry → Nat
  | none => 0
  | some e =>
    (((((((1 * 2 ^ 16 + e.asid.toNat) * 2 + (if e.global then 1 else 0)) * 2 ^ 45 + e.vpn.toNat) * 2 ^ 45 +
      e.levelMask.toNat) * 2 ^ 44 + e.ppn.toNat) * 2 ^ 64 + e.pte.toNat) * 2 ^ 64 + e.pteAddr.toNat)

/-- A compared field of the machine. -/
def mf (name : String) (g : RV64_Arch_Model.Machine → Nat) : String × (RefState → Nat) := (name, fun s => g s.1)

/-- A compared flag of the machine: 1 or 0. -/
def mb (name : String) (g : RV64_Arch_Model.Machine → Bool) : String × (RefState → Nat) :=
  (name, fun s => if g s.1 then 1 else 0)

/-- The compared fields of the reference state. -/
def fields : Array (String × (RefState → Nat)) := Id.run do
  let mut fs : Array (String × (RefState → Nat)) := #[mf "pc" (·.pc.toNat), mf "nextPC" (·.nextPC.toNat)]
  for i in [0:32] do
    fs := fs.push (mf s!"x{i}" fun a => (a.x ⟨i % 32, Nat.mod_lt _ (by decide)⟩).toNat)
  fs := fs ++ #[
    mf "priv" (privN ·.priv),
    mf "mstatus" (·.csr.mstatus.toNat), mf "misa" (·.csr.misa.toNat), mf "mie" (·.csr.mie.toNat),
    mf "mip" (·.csr.mip.toNat), mf "mtvec" (·.csr.mtvec.toNat), mf "mscratch" (·.csr.mscratch.toNat),
    mf "mepc" (·.csr.mepc.toNat), mf "mcause" (·.csr.mcause.toNat), mf "mtval" (·.csr.mtval.toNat),
    mf "mcountinhibit" (·.csr.mcountinhibit.toNat), mf "mcycle" (·.csr.mcycle.toNat),
    mf "minstret" (·.csr.minstret.toNat), mf "mtime" (·.csr.mtime.toNat), mf "mtimecmp" (·.csr.mtimecmp.toNat),
    mf "tselect" (·.csr.tselect.toNat), mf "medeleg" (·.csr.medeleg.toNat), mf "mideleg" (·.csr.mideleg.toNat),
    mf "mcounteren" (·.csr.mcounteren.toNat), mf "scounteren" (·.csr.scounteren.toNat),
    mf "menvcfg" (·.csr.menvcfg.toNat), mf "senvcfg" (·.csr.senvcfg.toNat), mf "stvec" (·.csr.stvec.toNat),
    mf "sscratch" (·.csr.sscratch.toNat), mf "sepc" (·.csr.sepc.toNat), mf "scause" (·.csr.scause.toNat),
    mf "stval" (·.csr.stval.toNat), mf "satp" (·.csr.satp.toNat),
    mb "minstret_increment" (·.minstret_increment), mb "res_valid" (·.res_valid), mf "res_addr" (·.res_addr.toNat)]
  for i in [0:64] do
    fs := fs.push (mf s!"tlb[{i}]" fun a => tlbN (a.tlb.get ⟨i % 64, Nat.mod_lt _ (by decide)⟩))
  fs := fs ++ #[
    mb "prof_misaWritable" (·.prof.misaWritable), mb "prof_triggers" (·.prof.triggers),
    mf "htif_tohost_base" (optN ·.htif.tohost_base), mf "htif_tohost" (·.htif.tohost.toNat),
    mb "htif_done" (·.htif.done), mf "htif_exit_code" (·.htif.exit_code.toNat),
    mf "htif_cmd_write" (·.htif.cmd_write.toNat), mf "htif_payload_writes" (·.htif.payload_writes.toNat)]
  return fs.push ("insnCnt", fun s => s.2)

/-! ## The output lines -/

/-- ` <c>=<n>` for a counter, nothing without one. -/
def counterText : Option (String × Nat) → String
  | none => ""
  | some (c, n) => s!" {c}={n}"

/-- `<name> SAME steps=… verdict=… minstret=…[ <c>=<n>]` -/
def sameLine (name : String) (steps : Nat) (verdict : String) (minstret : Nat) (counter : Option (String × Nat)) :
    String :=
  s!"{name} SAME steps={steps} verdict={verdict} minstret={minstret}" ++ counterText counter

/-- `<name> DIFF step=… pc=… insn=…` -/
def diffLine (name : String) (step pc : Nat) (insn : String) : String :=
  s!"{name} DIFF step={step} pc={hexW pc 16} insn={insn}"

/-- `  <field> <l₁>=<u> <l₂>=<v>` -/
def fieldLine (field l₁ : String) (u : Nat) (l₂ : String) (v : Nat) : String :=
  s!"  {field} {l₁}={hexW u 1} {l₂}={hexW v 1}"

/-- `  mem[<addr>] <l₁>=<u> <l₂>=<v>` -/
def memLine (addr : Nat) (l₁ : String) (u : Nat) (l₂ : String) (v : Nat) : String :=
  s!"  mem[{hexW addr 8}] {l₁}={hexW u 2} {l₂}={hexW v 2}"

/-- A fetch's result, for reports: the word, the half-word (16-bit), or the fault. -/
def fetchText : RV64_Arch_Model.FetchResult → String
  | .F_Base w => hexW w.toNat 8
  | .F_RVC h => s!"{hexW h.toNat 4} (16-bit)"
  | .F_Error _ x => s!"(fetch fault at {hexW x.toNat 16})"

/-- `PASS` or `FAIL(<code>)` once HTIF reported the end, else `RUNNING`. -/
def verdictOf (a : RV64_Arch_Model.Machine) : String :=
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

/-- What the report of a step needs from the state before it, as plain values: its pc, its fetch, and the physical
addresses its store, SC or AMO can write. -/
structure Pre where
  pc    : Nat
  fetch : RV64_Arch_Model.FetchResult
  fp    : List Nat

/-- The step's pc, fetch and footprint on the machine `a`: the instruction fetched (translated as Sail fetches it),
decoded, and its footprint (`Fast_Engine.footOf`) on the machine after the fetch. A step that traps or takes an
interrupt writes nothing there, so the bytes compared are then the same in both views unless an engine wrote them. -/
def preOf (a : RV64_Arch_Model.Machine) : Pre :=
  let (f, a') := RV64_Arch_Model.fetch a
  let fp := match f with
    | .F_Base w => Fast_Engine.footList (Fast_Engine.footOf a' (RV64_Arch_Model.ext_decode a w))
    | .F_RVC h => Fast_Engine.footList (Fast_Engine.footOf a' (RV64_Arch_Model.ext_decode_compressed h))
    | .F_Error _ _ => []
  { pc := a.pc.toNat, fetch := f, fp }

/-- `  <E₁> stepped, <E₂> stopped (done)` and the like: two engines that stopped differently. -/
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

/-- What the harness keeps from one step to the next, as plain values: what the report of the next step needs
(`Pre`, from `E₂`'s view after this step), the steps so far, `E₁`'s counters so far, and the addresses the stores
wrote. -/
structure Carry where
  pre      : Pre
  steps    : Nat
  counters : Counters
  touched  : Array Nat

/-- How a core step ended, as `run s 1`'s stop: `fuel` when it stepped. -/
def stopOf {σ : Type} : Except (Stop × σ) (Unit × σ) → Stop
  | .ok _ => .fuel
  | .error (st, _) => st

/-- The harness's checker (`Sim.Lockstep_Checker`). After a step of both: `E₁`'s view changed by `pv` (the
control), then the views compared field by field and at the bytes the step can write (`Pre`). Two stops: both at the
program's end, the run's end (`finish`); both at a step they do not model, `UNSUPPORTED`; otherwise a `DIFF` naming
how each stopped. -/
def lockstepChecker {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (init : LIFT.Mem)
    (addrs : Array Nat) (pv : Option (Nat × (RefState → RefState))) :
    Sim.Lockstep_Checker Unit Stop σ₁ Unit Stop σ₂ Carry Outcome where
  stepped i c _ s₁ k _ s₂ :=
    let cs := addCounters c.counters k
    let v₁ := viewAt pv (i + 1) (E₁.view s₁)
    let v₂ := E₂.view s₂
    let d := c.pre.fp.foldl (init := diffs E₁.name E₂.name v₁ v₂) fun d addr =>
      let u := (v₁.1.mem addr).toNat
      let v := (v₂.1.mem addr).toNat
      if u != v then d.push (memLine addr E₁.name u E₂.name v) else d
    if d.isEmpty then
      .ok (s₁, s₂, { pre := preOf v₂.1, steps := c.steps + 1, counters := cs,
                     touched := c.touched ++ c.pre.fp.toArray })
    else
      .error { status := "DIFF", line := diffLine name (i + 1) c.pre.pc (fetchText c.pre.fetch), details := d }
  stopped i c r₁ r₂ :=
    match r₁, r₂ with
    | .error (.done, s₁'), .error (.done, s₂') =>
      finish E₁ E₂ name init addrs pv i s₁' s₂' c.steps c.counters c.touched
    | .error (.unsupported, _), .error (.unsupported, _) =>
      { status := "UNSUPPORTED", steps := c.steps, counters := c.counters,
        line := s!"{name} UNSUPPORTED step={i + 1} pc={hexW c.pre.pc 16}" ++ counterText c.counters[0]? }
    | a, b =>
      { status := "DIFF", line := diffLine name (i + 1) c.pre.pc (fetchText c.pre.fetch),
        details := #[s!"  {E₁.name.capitalize} {stopText (stopOf a)}, {E₂.name.capitalize} {stopText (stopOf b)}"] }

/-- Run `E₁` from `s₁` and `E₂` from `s₂` in lockstep (`Sim.lockstepLoop` with `lockstepChecker`), for at most
`maxSteps` steps. `init` is the start memory, `addrs` the addresses compared at the end where `E₁` changed them.
`pv` perturbs `E₁`'s view from the given step on (the control). -/
def run {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (s₁ : σ₁) (s₂ : σ₂) (init : LIFT.Mem)
    (addrs : Array Nat) (maxSteps : Nat) (pv : Option (Nat × (RefState → RefState)) := none) : Outcome :=
  let ((s₁, _, _), cs) := E₁.runStats s₁ 0
  let v₂ := E₂.view s₂
  let d0 := diffs E₁.name E₂.name (viewAt pv 0 (E₁.view s₁)) v₂
  if !d0.isEmpty then
    { status := "DIFF", line := s!"{name} DIFF step=0 (after the start)", details := d0 }
  else
    Sim.lockstepLoop E₁.toEngineCore E₂.toEngineCore (lockstepChecker E₁ E₂ name init addrs pv)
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

/-- The image's page table, built once (not inlined: the start memory reads this table, and does not build it again
at each address). -/
@[noinline] def pagesIO (img : HDLProof.Run.Image) : IO (Std.HashMap Nat ByteArray) := pure (Run.pagesOfImage img)

/-- `run` on an image, with HTIF at `tohost` when given. The start memory is the image's (`Run.memOfPages` of its
page table). -/
def runImage {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (name : String) (img : HDLProof.Run.Image)
    (tohost : Option Nat) (maxSteps : Nat) (pv : Option (Nat × (RefState → RefState)) := none) : IO Outcome := do
  let s₁ ← loadIO E₁ img tohost
  let s₂ ← loadIO E₂ img tohost
  let p ← pagesIO img
  pure (run E₁ E₂ name s₁ s₂ (Run.memOfPages p) (imageAddrs img) maxSteps pv)

def report (o : Outcome) : IO Unit := do
  IO.println o.line
  for l in o.details do IO.println l

/-! ## Programs: self-tests, random programs, ELFs -/

/-- `<E₁> against <E₂>` -/
def pairText {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : String := s!"{E₁.name} against {E₂.name}"

/-- The image of a self-test: its bytes at 0x80000000. -/
def selfImage (prog : ByteArray) : HDLProof.Run.Image := HDLProof.Run.imageOfBin prog 0x80000000

def selftest {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : IO UInt32 := do
  let mut bad := 0
  for (name, prog, want) in Programs.selftests do
    let o ← runImage E₁ E₂ name (selfImage prog) (some Programs.tohostAt) 100000
    report o
    unless o.status == "SAME" && o.verdict == want do
      if o.status == "SAME" then IO.println s!"  (expected verdict {want})"
      bad := bad + 1
  let n := Programs.selftests.length
  if bad == 0 then
    IO.println s!"PASS rv64_engine_lockstep_selftest: {pairText E₁ E₂}: {n} programs, the same at every step, verdicts as expected"
    return 0
  IO.println s!"FAIL rv64_engine_lockstep_selftest: {pairText E₁ E₂}: {bad} of {n} programs"
  return 1

def random {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (count steps seed body : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut total := 0
  let mut ended := 0
  let mut cs : Counters := #[]
  for k in [0:count] do
    let sd := seed + k
    let img := HDLProof.Run.imageOfBin (Programs.randomProgram sd body) Programs.rpBase
    let o ← runImage E₁ E₂ s!"random seed={sd}" img (some Programs.rpTohost) steps
    report o
    if o.status == "SAME" then
      total := total + o.steps; cs := addCounters cs o.counters
      if o.verdict == "PASS" then ended := ended + 1
    else bad := bad + 1
  if bad == 0 then
    let ct := ", ".intercalate (cs.toList.map fun (c, n) => s!"{c} {n}")
    IO.println s!"PASS rv64_engine_lockstep_random: {pairText E₁ E₂}: {count} programs (seeds {seed}..{seed + count - 1}, {body} body instructions, at most {steps} steps; {ended} reached their end), {total} steps ({E₁.name}'s counters: {ct}), all the same"
    return 0
  IO.println s!"FAIL rv64_engine_lockstep_random: {pairText E₁ E₂}: {bad} differences of {count}"
  return 1

/-- Each ELF file, step by step, at most `max` steps; `tohost` from the ELF's symbol. -/
def elfs {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (paths : List String) (max : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut total := 0
  let mut verdicts : List (String × Nat) := []
  for path in paths do
    let b ← IO.FS.readBinFile path
    let name := (path.splitOn "/").getLast!
    match HDLProof.Run.parseElf b with
    | .error e => IO.println s!"{name} ERROR {e}"; bad := bad + 1
    | .ok img =>
      let o ← runImage E₁ E₂ name img (HDLProof.Run.elfSymbol? b "tohost") max
      report o
      if o.status == "SAME" then
        total := total + o.steps
        let vd := if o.verdict.startsWith "FAIL" then "FAIL" else o.verdict
        verdicts := match verdicts.find? (·.1 == vd) with
          | some _ => verdicts.map fun (v, n) => if v == vd then (v, n + 1) else (v, n)
          | none => verdicts ++ [(vd, 1)]
      else bad := bad + 1
  let n := paths.length
  if bad == 0 then
    let vt := ", ".intercalate (verdicts.map fun (v, k) => s!"{k} {v}")
    IO.println s!"PASS rv64_engine_lockstep_elf: {pairText E₁ E₂}: {n} programs ({vt}), {total} steps, the same at every step"
    return 0
  IO.println s!"FAIL rv64_engine_lockstep_elf: {pairText E₁ E₂}: {bad} of {n} programs"
  return 1

/-! ## Whole runs: the paths a driver takes -/

/-- The commit log of a run of at most `n` steps, how it ended, and its counters. -/
def logLines {σ : Type} (E : Engine σ) (s : σ) (n : Nat) : IO (Array String × (σ × Stop × Nat) × Counters) := do
  let buf ← IO.mkRef (#[] : Array String)
  let r ← E.logRun (fun l => buf.modify (·.push l)) s n
  return (← buf.get, r)

/-- A whole run of each engine on one program, by each path a driver takes: `run`, `runStats` and `logRun`. Each
path ends in the same fields, with the same stop reason and steps left, on both engines; the counters add up to the
steps; the commit logs are the same text. -/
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
  let vd := verdictOf v₁.1
  return { status := "SAME", verdict := vd, steps, counters := c₁,
           line := s!"{name} SAME steps={steps} verdict={vd} minstret={v₁.1.csr.minstret.toNat} log={log₁.size}" }

/-- Whole runs on the self-tests and `count` random programs. -/
def runs {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (count steps seed body : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut n := 0
  for (name, prog, _) in Programs.selftests do
    let o ← wholeRun E₁ E₂ name (selfImage prog) (some Programs.tohostAt) 100000
    report o
    n := n + 1
    if o.status != "SAME" then bad := bad + 1
  for k in [0:count] do
    let sd := seed + k
    let img := HDLProof.Run.imageOfBin (Programs.randomProgram sd body) Programs.rpBase
    let o ← wholeRun E₁ E₂ s!"random seed={sd}" img (some Programs.rpTohost) steps
    report o
    n := n + 1
    if o.status != "SAME" then bad := bad + 1
  if bad == 0 then
    IO.println s!"PASS rv64_engine_lockstep_runs: {pairText E₁ E₂}: {n} programs ({Programs.selftests.length} self-tests, {count} random), run, runStats and logRun end the same on both, counters add up to the steps, commit logs the same"
    return 0
  IO.println s!"FAIL rv64_engine_lockstep_runs: {pairText E₁ E₂}: {bad} of {n} programs"
  return 1

/-! ## Self-modifying programs (the engines with a decode cache) -/

/-- Whole runs (`wholeRun`) on the self-modifying programs (`Programs.smcPrograms`): the same on both engines, and each
program's own check passes (verdict PASS). Step by step each step is a run of one step, so a cache inside `run` starts
empty at every step; only whole runs reach its hits, its blocks and its invalidations. -/
def smc {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : IO UInt32 := do
  let mut bad := 0
  for (name, prog) in Programs.smcPrograms do
    let o ← wholeRun E₁ E₂ name (selfImage prog) (some Programs.tohostAt) 100000
    report o
    if o.status != "SAME" || o.verdict != "PASS" then bad := bad + 1
  let n := Programs.smcPrograms.length
  if bad == 0 then
    IO.println s!"PASS rv64_engine_lockstep_smc: {pairText E₁ E₂}: {n} self-modifying programs (an instruction rewritten by SW, SH, SB, by one SD rewriting two, by a SW from another page, by a SW inside a block, and through another virtual page under Sv39, after it ran), run, runStats and logRun end the same on both, each program's check passes"
    return 0
  IO.println s!"FAIL rv64_engine_lockstep_smc: {pairText E₁ E₂}: {bad} of {n} programs"
  return 1

/-! ## The control -/

/-- Perturbations of a view: a name, the start of the line that must report it, the change. -/
def viewPerturbations : List (String × String × (RefState → RefState)) := [
  ("pc", "  pc ", fun (a, c) => ({ a with pc := a.pc + 4#64 }, c)),
  ("x12", "  x12 ", fun (a, c) => ({ a with x := fun j => if j.val = 12 then a.x j + 1#64 else a.x j }, c)),
  ("x0 (stored)", "  x0 ", fun (a, c) => ({ a with x := fun j => if j.val = 0 then 7#64 else a.x j }, c)),
  ("mstatus", "  mstatus ", fun (a, c) => (a.setCsr { a.csr with mstatus := a.csr.mstatus ^^^ 0x40000#64 }, c)),
  ("satp", "  satp ", fun (a, c) => (a.setCsr { a.csr with satp := a.csr.satp ^^^ 0x1#64 }, c)),
  ("minstret", "  minstret ", fun (a, c) => (a.setCsr { a.csr with minstret := a.csr.minstret + 1#64 }, c)),
  ("priv", "  priv ", fun (a, c) => ({ a with priv := .user }, c)),
  ("tlb", "  tlb[7] ", fun (a, c) =>
    ({ a with tlb := a.tlb.set 7 (some { asid := 0, global := true, vpn := 0x80007, levelMask := 0,
                                         ppn := 0x80007, pte := 0xCF, pteAddr := 0x80006038 }) }, c)),
  ("reservation", "  res_valid ", fun (a, c) => ({ a with res_valid := !a.res_valid }, c)),
  ("profile", "  prof_triggers ", fun (a, c) => ({ a with prof := { a.prof with triggers := !a.prof.triggers } }, c)),
  ("htif", "  htif_payload_writes ", fun (a, c) => ({ a with htif := { a.htif with payload_writes := 5#4 } }, c)),
  ("tick count", "  insnCnt ", fun (a, c) => (a, 1 - c)),
  ("memory", "  mem[0x80003000] ", fun (a, c) => ({ a with mem := a.mem.write 0x80003000 0x5A#8 }, c))]

/-- Broken copies of an engine, for the control of whole runs: a name, the start of the line that must report it,
the copy (its counters one too many, its commit lines changed, its run one step short). -/
def brokenPaths {σ : Type} (E : Engine σ) : List (String × String × Engine σ) := [
  ("counters", "  counters: ",
    { E with runStats := fun s n => let r := E.runStats s n; (r.1, r.2.map fun (k, v) => (k, v + 1)) }),
  ("commit log", "  commit log: ", { E with commitLine := fun s s' => (E.commitLine s s').map (· ++ " ") }),
  ("run", "  run: ", { E with run := fun s n => E.run s (n - 1) })]

/-- The loop of a copy of `E` that changes the state after each step (`stepFix`). -/
def stepFixLoop {σ α : Type} (E : Engine σ) (pre : σ → α) (fix : α → σ → σ) :
    σ → Nat → Counters → (σ × Stop × Nat) × Counters
  | s, 0, cs => ((s, .fuel, 0), cs)
  | s, n + 1, cs =>
    let a := pre s
    match E.runStats s 1 with
    | ((s', .fuel, _), c) => stepFixLoop E pre fix (fix a s') n (addCounters cs c)
    | ((s', st, _), c) => ((s', st, n + 1), addCounters cs c)

/-- A copy of `E` that runs one step at a time and changes the state after each step by `fix`, from the plain values
`pre` takes of the state before the step (no state is held across a step). It has `E`'s name and commit lines and no
checkpoints. -/
def stepFix {σ α : Type} (E : Engine σ) (pre : σ → α) (fix : α → σ → σ) : Engine σ :=
  { E with
    run := fun s n => (stepFixLoop E pre fix s n #[]).1
    runStats := fun s n => stepFixLoop E pre fix s n #[]
    save? := none
    restore? := none }

/-- The 32-bit instruction at the pc of the machine `a`, as Sail fetches it (0 for a fault or a compressed one). -/
def wordAt (a : RV64_Arch_Model.Machine) : UInt32 :=
  match (RV64_Arch_Model.fetch a).1 with
  | .F_Base w => w.toNat.toUInt32
  | _ => 0

/-- ADDW (`opcode` 0x3B, `funct3` 0, `funct7` 0) with a destination other than x0. -/
def isAddw (w : UInt32) : Bool := w &&& 0xFE00707F == 0x0000003B && (w >>> 7) &&& 31 != 0

/-- SFENCE.VMA (any `rs1`, `rs2`). -/
def isSfence (w : UInt32) : Bool := w &&& 0xFE007FFF == 0x12000073

/-- The copies of an engine on `Fast_Engine`'s state that break an RV64 detail, each with the self-test that shows
it: a name, the start of the line that must report it, the program, the copy.
- `addw`: the ADDW arm writes its 32-bit sum zero-extended, not sign-extended (after an ADDW that retired, the
  destination's upper half cleared); `wops`' first check (0x7fffffff + 1 into x10) shows it in x10.
- `software TLB`: the software TLB (`Hot.tags`, `Hot.pas`) of the state before an SFENCE.VMA kept after it, so the
  next accesses hit the flushed entries on the fast path; `sv39` shows it: the step after its SFENCE.VMA fetches and
  loads through the old entries, where `arch` walks the page table again and refills Sail's TLB.
- `superpage`: the superpage's leaf PTE (`Sp.lv`) refreshed from memory after every step, so the superpage's lookup
  keeps hitting with the old permission bits after a store changed the leaf; `superpage` shows it: its store through
  the 2 MiB page made read-only succeeds on the fast path, where `arch` walks the table again and faults. -/
def brokenFast (E : Engine Fast_Engine.M) : List (String × String × ByteArray × Engine Fast_Engine.M) := [
  ("addw", "  x10 ", Programs.wops,
    stepFix E (fun m => (m.pc, wordAt (Fast_Engine.view m).1)) fun (pc, w) m' =>
      if isAddw w && m'.pc == pc + 4 then
        let rd := Fast_Engine.Reg.ofLow ((w >>> 7) &&& 31)
        { m' with x := Fast_Engine.rset m'.x rd (Fast_Engine.rget m'.x rd &&& 0xFFFFFFFF) }
      else m'),
  ("software TLB", "  tlb[", Programs.sv39,
    stepFix E (fun m => (wordAt (Fast_Engine.view m).1, m.k.hot.tags, m.k.hot.pas)) fun (w, tags, pas) m' =>
      if isSfence w then { m' with k := { m'.k with hot := { m'.k.hot with tags := tags, pas := pas } } } else m'),
  ("superpage", "  pc ", Programs.superpage,
    stepFix E (fun _ => ()) fun _ m' =>
      let s := m'.k.hot.sp
      { m' with k := { m'.k with hot := { m'.k.hot with
          sp := { s with lv := Fast_Engine.rd64 m'.pages s.la.toUInt32 } } } })]

/-- The same two breaks on `arch`'s state: the ADDW result zero-extended; Sail's TLB before an SFENCE.VMA kept after
it. -/
def brokenArch : List (String × String × ByteArray × Engine ArchState) := [
  ("addw", "  x10 ", Programs.wops,
    stepFix archEngine (fun s => (s.m.pc, wordAt s.m)) fun (pc, w) s' =>
      if isAddw w && s'.m.pc == pc + 4#64 then
        let rd := ((w >>> 7) &&& 31).toNat
        { s' with m := { s'.m with x := fun j => if j.val = rd then s'.m.x j &&& 0xFFFFFFFF#64 else s'.m.x j } }
      else s'),
  ("TLB", "  tlb[", Programs.sv39,
    stepFix archEngine (fun s => (wordAt s.m, s.m.tlb)) fun (w, tlb) s' =>
      if isSfence w then { s' with m := { s'.m with tlb := tlb } } else s')]

/-- The harness's control, for any two engines: each perturbation of `E₁`'s view, from step 40 of the `sv39`
self-test on, must be reported in its field (the memory byte, which no instruction touches, only at the end); each
broken copy of `E₁` of `brokenPaths` must be reported by the comparison of whole runs of `sv39`; and each copy of
`broken` (`brokenFast`, `brokenArch`) must be reported step by step on its program, in its field. -/
def control {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) (broken : List (String × String × ByteArray × Engine σ₁)) :
    IO UInt32 := do
  let img := selfImage Programs.sv39
  let th := some Programs.tohostAt
  let mut bad := 0
  for (name, want, f) in viewPerturbations do
    let o ← runImage E₁ E₂ s!"control {name}" img th 100000 (some (40, f))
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
  for (name, want, prog, B) in broken do
    let o ← runImage B E₂ s!"control {name}" (selfImage prog) th 100000
    match o.status == "DIFF", o.details.find? (·.startsWith want) with
    | true, some l => IO.println s!"caught {name}: {o.line}:{l}"
    | _, _ =>
      bad := bad + 1
      IO.println s!"MISSED {name}: {o.line}"
      for l in o.details do IO.println l
  let n := viewPerturbations.length
  let k := (brokenPaths E₁).length + broken.length
  if bad == 0 then
    IO.println s!"PASS rv64_engine_lockstep_control: {pairText E₁ E₂}: {n} perturbations of {E₁.name}'s view and {k} broken copies of {E₁.name} ({", ".intercalate (((brokenPaths E₁).map (·.1)) ++ broken.map (·.1))}), each reported"
    return 0
  IO.println s!"FAIL rv64_engine_lockstep_control: {pairText E₁ E₂}: {bad} of {n + k} perturbations not reported"
  return 1

end LIFTRV64Sail.EngineLockstep
