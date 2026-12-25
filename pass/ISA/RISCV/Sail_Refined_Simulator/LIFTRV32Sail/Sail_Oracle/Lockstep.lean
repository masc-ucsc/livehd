/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# lift_lockstep: `RV32_Arch_Model` against Sail, step by step

    lift_lockstep <elf> [max:N] [fill:KiB]
    lift_lockstep selftest
    lift_lockstep control
    lift_lockstep random [count:N] [steps:N] [seed:S] [body:N]
    lift_lockstep decode [count:N] [seed:S]
    lift_lockstep image <bin>... [base:A] [plat:RB,RS,OB,OS,CB,CS] [reset:PC] [misa:V] [max:N] [fill:KiB] [stop:trap]

`RV32_Arch_Model` (`LIFTRV32Sail/RV32_Arch_Model`) is LIFT's plain model of Sail RISC-V's RV32IMC configuration. This
driver runs it and Sail's own Lean model (`LeanRV32IMC`) side by side on the same program.

Start: both start as `lift_oracle` does (`Sail_Oracle/Main.lean`): every Sail register at its default,
then `sail_model_init`, `set_pc_reset_address <entry>`, `enable_htif <tohost>`, `init_model`,
`init_boot_requirements`; `RV32_Arch_Model.init` is the same state. Memory: the first `fill` KiB of RAM
(default 64) are zero, then the program's segments; `RV32_Arch_Model`'s memory is the same bytes (0
elsewhere).

Steps: the oracle's loop. Each step is Sail's `try_step` and `RV32_Arch_Model.try_step`; every
`plat_insns_per_tick` = 2 steps that did not wait, both get `tick_clock`. It stops when HTIF says
done (Sail's `htif_done`), at `max` steps (default 10^6), or at the first difference. The loop is
LiveHD's one lockstep harness (`Sim.lockstepLoop`, `formal/lean/LeanSemanticPrimitives/Sim/Engine_Lockstep.lean`)
on the two models as core engines (`sailLockstepEngine`, `archLockstepEngine`: one `try_step` each, a
stop when HTIF says done), with this file's checker (`lockstepChecker`: the waiting flags, the clock,
the control's perturbation, the comparison) and end (`finish`). Each model tests its own HTIF `done`;
the two are compared after every step, so they stop together (a step where only one of them reports
it would be a difference of the stops).

Compared after every step (and after the start):
- pc and nextPC, x1..x31, the privilege;
- every CSR `RV32_Arch_Model` models: mstatus (64 bits), misa, mie, mip, mtvec, mscratch, mepc, mcause,
  mtval, mcountinhibit, mcycle, minstret, mtime, mtimecmp, tselect, and minstret_increment;
- the HTIF state: tohost_base, tohost, done, exit_code, cmd_write, payload_writes;
- the platform's memory map: Sail's six `plat_*` registers against `RV32_Arch_Model`'s `Machine.plat`;
- the memory bytes the step's store wrote (the store's address and width, from the instruction);
- on Sail's side, the registers `RV32_Arch_Model` takes as constants (`RV32_Arch_Model/Machine.lean`): medeleg, mideleg,
  mcounteren, scounteren, menvcfg, senvcfg, mseccfg, satp, mcyclecfg, minstretcfg, elp, the
  machine information CSRs, and `hart_state` (active).
At the end, every byte of the fill, of the segments and of every store is compared.

Output, one line per program, in the format of every lockstep of route 1 (`EngineLockstep.lean`,
whose line functions it uses; `pass/ISA/formats/isa_engine.md`), with the labels `sail` and `arch`:
- `<name> SAME steps=… verdict=PASS|FAIL(<code>)|RUNNING minstret=…`: no difference;
- `<name> UNSUPPORTED step=… pc=… half=…`: a step `RV32_Arch_Model` does not model (a compressed instruction
  before milestone M4's C slice; none since, and an ELF run that stops so fails); every step before it
  was the same;
- `<name> DIFF step=… pc=… insn=…`, then one line per differing field: `  <field> sail=… arch=…`;
- `<name> ERROR …`: Sail's model failed (for example a read of a byte never written).
Exit 0 when no program has DIFF or ERROR (and, for `selftest`, every verdict is the expected one).

`selftest` runs the directed programs of `Programs.lean`. `control` checks the harness itself:
five perturbations of `RV32_Arch_Model`'s state (a register, a CSR, the privilege, HTIF, an untouched memory
byte) must each be reported as a difference in that field. `random` runs `count` random programs
(default 100) of `body` instructions (default 1000), seeds `seed`, `seed+1`, … (default 1), each
for at most `steps` steps (default 2000). `decode` compares `RV32_Arch_Model.ext_decode` with Sail's decoder on
every opcode × funct3 × funct7 (three register choices) and on `count` random words (default
200000), with `misa.M` on and off, and on the compressed half-word 0. `image` runs raw program
images on a platform given on the command line (`startSeqOn`, `RV32_Arch_Model.initOn`; section "A raw
image on a platform given on the command line" below).
-/
import LeanRV32IMC
import HDLProof.Run.Image
import LIFTRV32Sail.Sail_Oracle.Regs
import LIFTRV32Sail.Sail_Oracle.Start
import LIFTRV32Sail.Sail_Oracle.Programs
import LIFTRV32Sail.Fast_Arch_Proof.Loader
import LIFTRV32Sail.RV32_Arch_Model.Step
import LIFTRV32Sail.EngineLockstep
import LeanSemanticPrimitives.Sim.Engine_Lockstep

open PreSail Sail LeanRV32IMC.Functions

namespace LIFTRV32Sail.Lockstep

abbrev St := SequentialState RegisterType trivialChoiceSource

/-- Run one Sail action; the state comes back in both cases (`lift_oracle`'s `runM`). -/
def runM (m : SailM α) (s : St) : Except String α × St :=
  match m.run s with
  | .ok a s => (.ok a, s)
  | .error e s => (.error e.print, s)

/-- The value that marks a Sail register missing from the map (never expected). -/
def missing : Nat := 2 ^ 80

@[inline] def get (s : St) (r : Register) (f : RegisterType r → Nat) : Nat :=
  match s.regs.get? r with
  | some v => f v
  | none => missing

/-- Register x`i` of Sail's state (1 ≤ i ≤ 31). -/
def xVal (s : St) : Nat → Nat
  | 1 => get s .x1 (·.toNat)
  | 2 => get s .x2 (·.toNat)
  | 3 => get s .x3 (·.toNat)
  | 4 => get s .x4 (·.toNat)
  | 5 => get s .x5 (·.toNat)
  | 6 => get s .x6 (·.toNat)
  | 7 => get s .x7 (·.toNat)
  | 8 => get s .x8 (·.toNat)
  | 9 => get s .x9 (·.toNat)
  | 10 => get s .x10 (·.toNat)
  | 11 => get s .x11 (·.toNat)
  | 12 => get s .x12 (·.toNat)
  | 13 => get s .x13 (·.toNat)
  | 14 => get s .x14 (·.toNat)
  | 15 => get s .x15 (·.toNat)
  | 16 => get s .x16 (·.toNat)
  | 17 => get s .x17 (·.toNat)
  | 18 => get s .x18 (·.toNat)
  | 19 => get s .x19 (·.toNat)
  | 20 => get s .x20 (·.toNat)
  | 21 => get s .x21 (·.toNat)
  | 22 => get s .x22 (·.toNat)
  | 23 => get s .x23 (·.toNat)
  | 24 => get s .x24 (·.toNat)
  | 25 => get s .x25 (·.toNat)
  | 26 => get s .x26 (·.toNat)
  | 27 => get s .x27 (·.toNat)
  | 28 => get s .x28 (·.toNat)
  | 29 => get s .x29 (·.toNat)
  | 30 => get s .x30 (·.toNat)
  | _ => get s .x31 (·.toNat)

def privSail : Privilege → Nat
  | .User => 0 | .Supervisor => 1 | .Machine => 3 | .VirtualUser => 4 | .VirtualSupervisor => 5

def privArch : LIFTRV.Priv → Nat
  | .user => 0 | .supervisor => 1 | .machine => 3

def optNat : Option (BitVec 34) → Nat
  | none => 2 ^ 40
  | some b => b.toNat

/-- A compared field: its name, its value in Sail's state and in `RV32_Arch_Model`'s. -/
structure Field where
  name : String
  sail : St → Nat
  arch : RV32_Arch_Model.Machine → Nat

def fields : Array Field := Id.run do
  let mut fs : Array Field := #[
    ⟨"pc", fun s => get s .PC (·.toNat), fun m => m.pc.toNat⟩,
    ⟨"nextPC", fun s => get s .nextPC (·.toNat), fun m => m.nextPC.toNat⟩]
  for i in [1:32] do
    fs := fs.push ⟨s!"x{i}", fun s => xVal s i,
      fun m => m.toState.readX ⟨i % 32, Nat.mod_lt _ (by decide)⟩ |>.toNat⟩
  fs := fs ++ #[
    ⟨"cur_privilege", fun s => get s .cur_privilege privSail, fun m => privArch m.priv⟩,
    ⟨"mstatus", fun s => get s .mstatus (·.toNat), fun m => m.csr.mstatus.toNat⟩,
    ⟨"misa", fun s => get s .misa (·.toNat), fun m => m.csr.misa.toNat⟩,
    ⟨"mie", fun s => get s .mie (·.toNat), fun m => m.csr.mie.toNat⟩,
    ⟨"mip", fun s => get s .mip (·.toNat), fun m => m.csr.mip.toNat⟩,
    ⟨"mtvec", fun s => get s .mtvec (·.toNat), fun m => m.csr.mtvec.toNat⟩,
    ⟨"mscratch", fun s => get s .mscratch (·.toNat), fun m => m.csr.mscratch.toNat⟩,
    ⟨"mepc", fun s => get s .mepc (·.toNat), fun m => m.csr.mepc.toNat⟩,
    ⟨"mcause", fun s => get s .mcause (·.toNat), fun m => m.csr.mcause.toNat⟩,
    ⟨"mtval", fun s => get s .mtval (·.toNat), fun m => m.csr.mtval.toNat⟩,
    ⟨"mcountinhibit", fun s => get s .mcountinhibit (·.toNat), fun m => m.csr.mcountinhibit.toNat⟩,
    ⟨"mcycle", fun s => get s .mcycle (·.toNat), fun m => m.csr.mcycle.toNat⟩,
    ⟨"minstret", fun s => get s .minstret (·.toNat), fun m => m.csr.minstret.toNat⟩,
    ⟨"mtime", fun s => get s .mtime (·.toNat), fun m => m.csr.mtime.toNat⟩,
    ⟨"mtimecmp", fun s => get s .mtimecmp (·.toNat), fun m => m.csr.mtimecmp.toNat⟩,
    ⟨"tselect", fun s => get s .tselect (·.toNat), fun m => m.csr.tselect.toNat⟩,
    ⟨"minstret_increment", fun s => get s .minstret_increment (fun b => if b then 1 else 0),
      fun m => if m.minstret_increment then 1 else 0⟩,
    ⟨"htif_tohost_base", fun s => get s .htif_tohost_base optNat, fun m => optNat m.htif.tohost_base⟩,
    ⟨"htif_tohost", fun s => get s .htif_tohost (·.toNat), fun m => m.htif.tohost.toNat⟩,
    ⟨"htif_done", fun s => get s .htif_done (fun b => if b then 1 else 0), fun m => if m.htif.done then 1 else 0⟩,
    ⟨"htif_exit_code", fun s => get s .htif_exit_code (·.toNat), fun m => m.htif.exit_code.toNat⟩,
    ⟨"htif_cmd_write", fun s => get s .htif_cmd_write (·.toNat), fun m => m.htif.cmd_write.toNat⟩,
    ⟨"htif_payload_writes", fun s => get s .htif_payload_writes (·.toNat), fun m => m.htif.payload_writes.toNat⟩,
    -- the platform's memory map: Sail's registers, `RV32_Arch_Model`'s `Machine.plat`
    ⟨"plat_ram_base", fun s => get s .plat_ram_base (·.toNat), fun m => m.plat.ram_base.toNat⟩,
    ⟨"plat_ram_size", fun s => get s .plat_ram_size (·.toNat), fun m => m.plat.ram_size.toNat⟩,
    ⟨"plat_rom_base", fun s => get s .plat_rom_base (·.toNat), fun m => m.plat.rom_base.toNat⟩,
    ⟨"plat_rom_size", fun s => get s .plat_rom_size (·.toNat), fun m => m.plat.rom_size.toNat⟩,
    ⟨"plat_clint_base", fun s => get s .plat_clint_base (·.toNat), fun m => m.plat.clint_base.toNat⟩,
    ⟨"plat_clint_size", fun s => get s .plat_clint_size (·.toNat), fun m => m.plat.clint_size.toNat⟩]
  return fs

/-- Sail registers `RV32_Arch_Model` takes as constants, with their values (`RV32_Arch_Model/Machine.lean`). -/
def constants : Array (String × (St → Nat) × Nat) := #[
  ("medeleg", fun s => get s .medeleg (·.toNat), 0),
  ("mideleg", fun s => get s .mideleg (·.toNat), 0),
  ("mcounteren", fun s => get s .mcounteren (·.toNat), 0),
  ("scounteren", fun s => get s .scounteren (·.toNat), 0),
  ("menvcfg", fun s => get s .menvcfg (·.toNat), 0),
  ("senvcfg", fun s => get s .senvcfg (·.toNat), 0),
  ("mseccfg", fun s => get s .mseccfg (·.toNat), 0),
  ("satp", fun s => get s .satp (·.toNat), 0),
  ("mcyclecfg", fun s => get s .mcyclecfg (·.toNat), 0),
  ("minstretcfg", fun s => get s .minstretcfg (·.toNat), 0),
  ("elp", fun s => get s .elp (·.toNat), 0),
  ("mvendorid", fun s => get s .mvendorid (·.toNat), 0),
  ("marchid", fun s => get s .marchid (·.toNat), 0),
  ("mimpid", fun s => get s .mimpid (·.toNat), 0),
  ("mhartid", fun s => get s .mhartid (·.toNat), 0),
  ("mconfigptr", fun s => get s .mconfigptr (·.toNat), 0),
  ("hart_state", fun s => get s .hart_state (fun h => match h with | .HART_ACTIVE () => 0 | _ => 1), 0)]

def hex (n : Nat) : String := "0x" ++ String.ofList (Nat.toDigits 16 n)

/-- The fields that differ, as report lines. -/
def diffs (s : St) (m : RV32_Arch_Model.Machine) : Array String := Id.run do
  let mut out := #[]
  for f in fields do
    let a := f.sail s
    let b := f.arch m
    if a != b then out := out.push (EngineLockstep.fieldLine f.name "sail" a "arch" b)
  for (n, g, v) in constants do
    let a := g s
    if a != v then out := out.push s!"  {n} sail={hex a} (Arch takes it as the constant {hex v})"
  return out

def sailByte (s : St) (a : Nat) : Nat := ((s.mem.get? a).map (·.toNat)).getD 0

/-- The address and width of the store the next step would make, from `RV32_Arch_Model`'s view of the
instruction (none if it is not a store). -/
def storeFootprint (m : RV32_Arch_Model.Machine) : Option (Nat × Nat) :=
  match RV32_Arch_Model.fetch m with
  | .F_Base w =>
    match RV32_Arch_Model.ext_decode m w with
    | .STORE imm _ rs1 width => some ((RV32_Arch_Model.rX_bits m rs1 + imm.signExtend 32).toNat, width)
    | _ => none
  | _ => none

/-- The instruction at `RV32_Arch_Model`'s pc, for reports (as every lockstep of route 1 prints it). -/
def insnText (m : RV32_Arch_Model.Machine) : String := EngineLockstep.insnText m

/-- The start memory: `fill` KiB of zero RAM, then the segments (`lift_oracle`'s `initMem`). -/
def initMem (img : HDLProof.Run.Image) (fillKiB : Nat) : Std.ExtHashMap Nat (BitVec 8) := Id.run do
  let mut m : Std.ExtHashMap Nat (BitVec 8) := ∅
  for i in [0:fillKiB * 1024] do
    m := m.insert (0x80000000 + i) 0
  for seg in img.segments do
    for i in [0:seg.memsz] do
      let v : UInt8 := if i < seg.bytes.size then seg.bytes.get! i else 0
      m := m.insert (seg.addr + i) (BitVec.ofNat 8 v.toNat)
  return m

/-- The same bytes as a hash map, for `RV32_Arch_Model`'s start memory (a separate object, so Sail's map is
never shared). Built in `IO` by the callers and passed to `run` as a value: built inside `run`, the
compiler may move its construction into the memory function, which then rebuilds the map at
every read. -/
@[noinline] def initMemArch (img : HDLProof.Run.Image) (fillKiB : Nat) : Std.HashMap Nat (BitVec 8) := Id.run do
  let mut m : Std.HashMap Nat (BitVec 8) := {}
  for i in [0:fillKiB * 1024] do
    m := m.insert (0x80000000 + i) 0
  for seg in img.segments do
    for i in [0:seg.memsz] do
      let v : UInt8 := if i < seg.bytes.size then seg.bytes.get! i else 0
      m := m.insert (seg.addr + i) (BitVec.ofNat 8 v.toNat)
  return m

/-- `RV32_Arch_Model`'s start memory: the map's bytes, 0 elsewhere. -/
@[noinline] def memOfMap (h : Std.HashMap Nat (BitVec 8)) : LIFT.Mem := fun a => (h.get? a).getD 0

/-- How a lockstep run ended. -/
structure Outcome where
  status   : String          -- SAME, DIFF, UNSUPPORTED, ERROR
  line     : String
  details  : Array String := #[]
  verdict  : String := ""

def verdictOf (s : St) : String :=
  if get s .htif_done (fun b => if b then 1 else 0) == 1 then
    let c := get s .htif_exit_code (·.toNat)
    if c == 0 then "PASS" else s!"FAIL({c})"
  else "RUNNING"

/-- Why Sail's model did not step: HTIF said done, or Sail failed (its message). -/
inductive SailStop where
  | done
  | failed (msg : String)

/-- One step of Sail's model in the oracle's loop, as a core engine's step: its state is Sail's and the
count of steps that did not wait (`try_step` takes it); the output is whether the step waited. It stops
when HTIF says done, or when Sail fails. -/
def sailLockstepStep (p : St × Nat) : Except (SailStop × (St × Nat)) (Bool × (St × Nat)) :=
  let (st, steps) := p
  if get st .htif_done (fun b => if b then 1 else 0) == 1 then .error (.done, (st, steps))
  else
    match runM (try_step steps true) st with
    | (.ok w, s') => .ok (w, (s', if w then steps else steps + 1))
    | (.error e, s') => .error (.failed e, (s', steps))

/-- Sail's model as a core engine (`Sim.Engine_Core`) for the harness: one `try_step`
(`sailLockstepStep`); loaded already (`run` starts it). -/
def sailLockstepEngine : Sim.Engine_Core (St × Nat) Unit Bool SailStop St (St × Nat) where
  name := "sail"
  load p := p
  step _ p := sailLockstepStep p
  stepStats _ p := (sailLockstepStep p, #[])
  view p := p.1
  logLine _ _ := none
  save? := none
  restore? := none

/-- Why `RV32_Arch_Model` did not step: HTIF said done, or a step it does not model (the half-word). -/
inductive ArchStop where
  | done
  | unsupported (half : Nat)

/-- One step of `RV32_Arch_Model` in the oracle's loop: `try_step`; the output is whether it waited. It stops
when HTIF says done, or at a step it does not model. -/
def archLockstepStep (m : RV32_Arch_Model.Machine) : Except (ArchStop × RV32_Arch_Model.Machine) (Bool × RV32_Arch_Model.Machine) :=
  if m.htif.done then .error (.done, m)
  else
    match RV32_Arch_Model.try_step m with
    | .unsupported h => .error (.unsupported h.toNat, m)
    | .stepped aw m' => .ok (aw, m')

/-- `RV32_Arch_Model` as a core engine for the harness: one `try_step` (`archLockstepStep`). -/
def archLockstepEngine : Sim.Engine_Core RV32_Arch_Model.Machine Unit Bool ArchStop RV32_Arch_Model.Machine
    RV32_Arch_Model.Machine where
  name := "arch"
  load m := m
  step _ m := archLockstepStep m
  stepStats _ m := (archLockstepStep m, #[])
  view m := m
  logLine _ _ := none
  save? := none
  restore? := none

/-- What the harness keeps from one step to the next: the next step's pc, instruction and store
(from `RV32_Arch_Model`'s state before it), the steps that did not wait since the last clock tick, and the
addresses the stores wrote. -/
structure Carry where
  pc      : Nat
  insn    : String
  fp      : Option (Nat × Nat)
  insnCnt : Nat
  touched : Array Nat

def carryOf (m : RV32_Arch_Model.Machine) (insnCnt : Nat) (touched : Array Nat) : Carry :=
  { pc := m.pc.toNat, insn := insnText m, fp := storeFootprint m, insnCnt, touched }

/-- The end of a run with no difference: every byte of the start image and of every store, then the
`SAME` line. -/
def finish (name : String) (img : HDLProof.Run.Image) (fillKiB : Nat) (p : St × Nat) (m : RV32_Arch_Model.Machine)
    (touched : Array Nat) : Outcome := Id.run do
  let st := p.1
  let mut d := #[]
  let mut addrs : Array Nat := touched
  for k in [0:fillKiB * 1024] do addrs := addrs.push (0x80000000 + k)
  for seg in img.segments do
    for k in [0:seg.memsz] do addrs := addrs.push (seg.addr + k)
  for a in addrs do
    let sb := sailByte st a
    let ab := (m.mem a).toNat
    if sb != ab && d.size < 20 then d := d.push (EngineLockstep.memLine a "sail" sb "arch" ab)
  if !d.isEmpty then
    return { status := "DIFF", line := s!"{name} DIFF at the end (memory)", details := d }
  let v := verdictOf st
  return { status := "SAME", verdict := v,
           line := EngineLockstep.sameLine name p.2 v (get st .minstret (·.toNat)) none }

/-- The two stops' names in a report. -/
def sailStopText {σ : Type} : Except (SailStop × σ) (Bool × σ) → String
  | .ok _ => "stepped"
  | .error (.done, _) => "stopped (done)"
  | .error (.failed _, _) => "failed"

def archStopText {σ : Type} : Except (ArchStop × σ) (Bool × σ) → String
  | .ok _ => "stepped"
  | .error (.done, _) => "stopped (done)"
  | .error (.unsupported _, _) => "stopped (unsupported)"

/-- The harness's checker (`Sim.Lockstep_Checker`). After a step of both: the waiting flags compared,
then the clock (every `plat_insns_per_tick` steps that did not wait, both models tick), the control's
perturbation of `RV32_Arch_Model` after step `k`, the registers of `RV32_Arch_Model` read into an array every 64
steps (a function built by `writeX` grows by one closure per write), and the comparison: every field,
and the bytes of the step's store. Stops: Sail's failure is `ERROR`; `RV32_Arch_Model`'s step it does not
model is `UNSUPPORTED`; both at HTIF's done is the run's end (`finish`). -/
def lockstepChecker (name : String) (img : HDLProof.Run.Image) (fillKiB : Nat)
    (perturb : Option (Nat × (RV32_Arch_Model.Machine → RV32_Arch_Model.Machine))) :
    Sim.Lockstep_Checker Bool SailStop (St × Nat) Bool ArchStop RV32_Arch_Model.Machine Carry Outcome where
  stepped i c waiting p _ aw m :=
    if aw != waiting then
      .error { status := "DIFF", line := EngineLockstep.diffLine name (i + 1) c.pc c.insn,
               details := #[s!"  waiting sail={waiting} arch={aw}"] }
    else
      let insnCnt := if !waiting then c.insnCnt + 1 else c.insnCnt
      let ticked : Except Outcome ((St × Nat) × RV32_Arch_Model.Machine × Nat) :=
        if insnCnt == RV32_Arch_Model.plat_insns_per_tick then
          match runM (tick_clock ()) p.1 with
          | (.error e, _) => .error { status := "ERROR", line := s!"{name} ERROR step={i + 1} tick_clock: Sail: {e}" }
          | (.ok _, s2) => .ok ((s2, p.2), RV32_Arch_Model.tick_clock m, 0)
        else .ok (p, m, insnCnt)
      match ticked with
      | .error o => .error o
      | .ok (p, m, insnCnt) =>
        -- `control` only: change RV32_Arch_Model's state after step k, before the comparison
        let m := match perturb with
          | some (k, f) => if i + 1 == k then f m else m
          | none => m
        -- keep RV32_Arch_Model's register function short: the same 32 values, read once
        let m := if (i + 1) % 64 == 0 then
            let xs := m.x
            let arr : Array (BitVec 32) := Array.ofFn (n := 32) fun j => xs j
            { m with x := fun j => arr[j.val]! }
          else m
        let st := p.1
        let (d, touched) := Id.run do
          let mut d := diffs st m
          let mut touched := c.touched
          if let some (a, w) := c.fp then
            for k in [0:w] do
              touched := touched.push (a + k)
              let sb := sailByte st (a + k)
              let ab := (m.mem (a + k)).toNat
              if sb != ab then d := d.push (EngineLockstep.memLine (a + k) "sail" sb "arch" ab)
          return (d, touched)
        if !d.isEmpty then
          .error { status := "DIFF", line := EngineLockstep.diffLine name (i + 1) c.pc c.insn, details := d }
        else .ok (p, m, carryOf m insnCnt touched)
  stopped i c r₁ r₂ :=
    match r₁, r₂ with
    | .error (.failed e, _), _ =>
      { status := "ERROR",
        line := s!"{name} ERROR step={i + 1} pc={Fast_Engine.hexW c.pc 8} insn={c.insn}: Sail: {e}" }
    | .ok _, .error (.unsupported h, _) =>
      { status := "UNSUPPORTED", line := EngineLockstep.unsupportedLine name (i + 1) c.pc h none }
    | .error (.done, p), .error (.done, m) => finish name img fillKiB p m c.touched
    | a, b =>
      { status := "DIFF", line := EngineLockstep.diffLine name (i + 1) c.pc c.insn,
        details := #[s!"  Sail {sailStopText a}, Arch {archStopText b}"] }

/-- Run `img` on both models, in lockstep (`Sim.lockstepLoop` with `lockstepChecker`). `sailMem` and
`archMem` are its start memory (`initMem`, `initMemArch`). -/
def run (name : String) (img : HDLProof.Run.Image) (tohost : Option Nat) (fillKiB maxSteps : Nat)
    (sailMem : Std.ExtHashMap Nat (BitVec 8)) (archMem : Std.HashMap Nat (BitVec 8))
    (perturb : Option (Nat × (RV32_Arch_Model.Machine → RV32_Arch_Model.Machine)) := none) : Outcome := Id.run do
  let s0 : St := { regs := LIFTRV32Sail.Sail_Oracle.initRegs, choiceState := (), mem := sailMem,
                   tags := (), cycleCount := 0, sailOutput := #[] }
  let init : SailM Unit := do
    sail_model_init ()
    set_pc_reset_address (BitVec.ofNat 64 img.entry)
    if let some th := tohost then enable_htif (BitVec.ofNat 64 th)
    init_model ""
    init_boot_requirements ()
  let st ← match runM init s0 with
    | (.ok (), s) => pure s
    | (.error e, _) => return { status := "ERROR", line := s!"{name} ERROR init: {e}" }
  let m := RV32_Arch_Model.init (BitVec.ofNat 32 img.entry) (tohost.map (BitVec.ofNat 64 ·)) (memOfMap archMem)
  let d0 := diffs st m
  if !d0.isEmpty then
    return { status := "DIFF", line := s!"{name} DIFF step=0 (after the start)", details := d0 }
  return Sim.lockstepLoop sailLockstepEngine archLockstepEngine (lockstepChecker name img fillKiB perturb)
    (fun _ => ()) (fun _ c p m => finish name img fillKiB p m c.touched) maxSteps 0 (st, 0) m (carryOf m 0 #[])

/-- `run`, with the start memory built first. -/
def runIO (name : String) (img : HDLProof.Run.Image) (tohost : Option Nat) (fillKiB maxSteps : Nat)
    (perturb : Option (Nat × (RV32_Arch_Model.Machine → RV32_Arch_Model.Machine)) := none) : IO Outcome := do
  let sm ← pure (initMem img fillKiB)
  let am ← pure (initMemArch img fillKiB)
  pure (run name img tohost fillKiB maxSteps sm am perturb)

def report (o : Outcome) : IO Unit := do
  IO.println o.line
  for l in o.details do IO.println l

/-! ## Self-tests and random programs -/

def selftest : IO UInt32 := do
  let mut bad := 0
  for (name, prog, want) in LIFTRV32Sail.Programs.selftests do
    let img := HDLProof.Run.imageOfBin prog 0x80000000
    let o ← runIO name img (some LIFTRV32Sail.Programs.tohostAt) 64 100000
    report o
    unless o.status == "SAME" && o.verdict == want do
      if o.status == "SAME" then IO.println s!"  (expected verdict {want})"
      bad := bad + 1
  let n := LIFTRV32Sail.Programs.selftests.length
  if bad == 0 then
    IO.println s!"PASS lift_lockstep_selftest: {n} programs, Sail and Arch the same at every step, verdicts as expected"
    return 0
  IO.println s!"FAIL lift_lockstep_selftest: {bad} of {n} programs"
  return 1

/-- The harness's own control: each perturbation of `RV32_Arch_Model`'s state must be reported as a
difference in the named field (on `traps`, after step 40: a register, a CSR, the privilege, the HTIF
state, a memory byte no instruction touches, which only the final comparison sees). -/
def control : IO UInt32 := do
  let img := HDLProof.Run.imageOfBin LIFTRV32Sail.Programs.traps 0x80000000
  let cases : List (String × String × (RV32_Arch_Model.Machine → RV32_Arch_Model.Machine)) := [
    ("x12", "  x12 ", fun m => { m with toState := m.toState.writeX 12 (m.toState.readX 12 + 1#32) }),
    ("mstatus", "  mstatus ", fun m => m.setCsr { m.csr with mstatus := m.csr.mstatus ^^^ 0x80#64 }),
    ("cur_privilege", "  cur_privilege ", fun m => { m with priv := .user }),
    ("htif", "  htif_payload_writes ", fun m => { m with htif := { m.htif with payload_writes := 5#4 } }),
    ("memory", "  mem[0x80003000] ", fun m => { m with mem := m.mem.write 0x80003000 0x5A#8 })]
  let mut bad := 0
  for (name, want, f) in cases do
    let o ← runIO s!"control {name}" img (some LIFTRV32Sail.Programs.tohostAt) 64 100000 (some (40, f))
    if o.status == "DIFF" && o.details.any (·.startsWith want) then
      IO.println s!"caught {name}: {o.line}"
    else
      bad := bad + 1
      IO.println s!"MISSED {name}: {o.line}"
  if bad == 0 then
    IO.println s!"PASS lift_lockstep_control: {cases.length} perturbations of Arch, each reported in its field"
    return 0
  IO.println s!"FAIL lift_lockstep_control: {bad} of {cases.length} perturbations not reported"
  return 1

def random (count steps seed body : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut same := 0
  let mut unsup := 0
  let mut total := 0
  for k in [0:count] do
    let sd := seed + k
    let prog := LIFTRV32Sail.Programs.randomProgram sd body
    let img := HDLProof.Run.imageOfBin prog LIFTRV32Sail.Programs.rpBase
    let o ← runIO s!"random seed={sd}" img (some LIFTRV32Sail.Programs.rpTohost) 64 steps
    report o
    match o.status with
    | "SAME" =>
      same := same + 1
      -- `steps=N` is the first field after SAME
      total := total + ((o.line.splitOn "steps=")[1]!.splitOn " ")[0]!.toNat!
    | "UNSUPPORTED" => unsup := unsup + 1
    | _ => bad := bad + 1
  if bad == 0 && unsup == 0 then
    IO.println s!"PASS lift_lockstep_random: {count} programs (seeds {seed}..{seed + count - 1}, {body} body instructions, at most {steps} steps), {total} steps, all the same"
    return 0
  IO.println s!"FAIL lift_lockstep_random: {bad} differences or errors, {unsup} unsupported, {same} the same, of {count}"
  return 1

/-! ## The decoder sweep -/

/-- Sail's `instruction` as `RV32_Arch_Model.Instr` (the constructors `RV32_Arch_Model` decodes; none otherwise). -/
def ofSail : instruction → Option RV32_Arch_Model.Instr
  | .ILLEGAL w => some (.ILLEGAL w)
  | .C_ILLEGAL h => some (.C_ILLEGAL h)
  | .UTYPE (imm, .Regidx rd, op) => some (.UTYPE imm rd (match op with | .LUI => .LUI | .AUIPC => .AUIPC))
  | .JAL (imm, .Regidx rd) => some (.JAL imm rd)
  | .JALR (imm, .Regidx rs1, .Regidx rd) => some (.JALR imm rs1 rd)
  | .BTYPE (imm, .Regidx rs2, .Regidx rs1, op) => some (.BTYPE imm rs2 rs1 (match op with
      | .BEQ => .BEQ | .BNE => .BNE | .BLT => .BLT | .BGE => .BGE | .BLTU => .BLTU | .BGEU => .BGEU))
  | .ITYPE (imm, .Regidx rs1, .Regidx rd, op) => some (.ITYPE imm rs1 rd (match op with
      | .ADDI => .ADDI | .SLTI => .SLTI | .SLTIU => .SLTIU | .XORI => .XORI | .ORI => .ORI | .ANDI => .ANDI))
  | .SHIFTIOP (sh, .Regidx rs1, .Regidx rd, op) => some (.SHIFTIOP sh rs1 rd (match op with
      | .SLLI => .SLLI | .SRLI => .SRLI | .SRAI => .SRAI))
  | .RTYPE (.Regidx rs2, .Regidx rs1, .Regidx rd, op) => some (.RTYPE rs2 rs1 rd (match op with
      | .ADD => .ADD | .SUB => .SUB | .SLL => .SLL | .SLT => .SLT | .SLTU => .SLTU | .XOR => .XOR
      | .SRL => .SRL | .SRA => .SRA | .OR => .OR | .AND => .AND))
  | .LOAD (imm, .Regidx rs1, .Regidx rd, u, w) => some (.LOAD imm rs1 rd u w.toNat)
  | .STORE (imm, .Regidx rs2, .Regidx rs1, w) => some (.STORE imm rs2 rs1 w.toNat)
  | .FENCE (p, s) => some (.FENCE p s)
  | .FENCE_TSO () => some .FENCE_TSO
  | .ECALL () => some .ECALL
  | .MRET () => some .MRET
  | .SRET () => some .SRET
  | .EBREAK () => some .EBREAK
  | .WFI () => some .WFI
  | .FENCE_RESERVED (fm, p, s, .Regidx rs, .Regidx rd) => some (.FENCE_RESERVED fm p s rs rd)
  | .FENCEI_RESERVED (imm, .Regidx rs, .Regidx rd) => some (.FENCEI_RESERVED imm rs rd)
  | .MUL (.Regidx rs2, .Regidx rs1, .Regidx rd, op) =>
    some (.MUL rs2 rs1 rd { high := op.high, signed_rs1 := op.signed_rs1, signed_rs2 := op.signed_rs2 })
  | .DIV (.Regidx rs2, .Regidx rs1, .Regidx rd, u) => some (.DIV rs2 rs1 rd u)
  | .REM (.Regidx rs2, .Regidx rs1, .Regidx rd, u) => some (.REM rs2 rs1 rd u)
  | .CSRReg (csr, .Regidx rs1, .Regidx rd, op) => some (.CSRReg csr rs1 rd (match op with
      | .CSRRW => .CSRRW | .CSRRS => .CSRRS | .CSRRC => .CSRRC))
  | .CSRImm (csr, imm, .Regidx rd, op) => some (.CSRImm csr imm rd (match op with
      | .CSRRW => .CSRRW | .CSRRS => .CSRRS | .CSRRC => .CSRRC))
  | .FENCEI () => some .FENCEI
  | _ => none

def decode (count seed : Nat) : IO UInt32 := do
  let img := HDLProof.Run.imageOfBin (LIFTRV32Sail.Programs.addProgram 12) 0x80000000
  let s0 : St := { regs := LIFTRV32Sail.Sail_Oracle.initRegs, choiceState := (), mem := initMem img 0,
                   tags := (), cycleCount := 0, sailOutput := #[] }
  let init : SailM Unit := do
    sail_model_init ()
    set_pc_reset_address (BitVec.ofNat 64 0x80000000)
    init_model ""
  let mut st ← match runM init s0 with
    | (.ok (), s) => pure s
    | (.error e, _) => IO.println s!"FAIL lift_lockstep_decode: init: {e}"; return 1
  let m0 := RV32_Arch_Model.init 0x80000000#32 none (fun _ => 0)
  -- the words: every opcode × funct3 × funct7 with three register choices, then random words
  let mut words : Array Nat := #[]
  for op in [0:128] do
    for f3 in [0:8] do
      for f7 in [0:128] do
        for (rd, rs1, rs2) in [(0, 0, 0), (5, 0, 0), (0, 7, 9), (31, 17, 3)] do
          words := words.push (f7 <<< 25 ||| rs2 <<< 20 ||| rs1 <<< 15 ||| f3 <<< 12 ||| rd <<< 7 ||| op)
  let mut r : LIFTRV32Sail.Programs.Rng := ⟨UInt64.ofNat seed⟩
  for _ in [0:count] do
    let (x, r') := r.next; r := r'
    words := words.push (x.toNat % 2 ^ 32)
  let mut bad := 0
  let mut n := 0
  for mOn in [true, false] do
    let misaVal : BitVec 32 := if mOn then m0.csr.misa else RV32_Arch_Model.updateSubrange m0.csr.misa 12 12 0#1
    let (r0, s1) := runM (Sail.writeReg Register.misa misaVal) st
    st := s1
    if let .error e := r0 then IO.println s!"FAIL lift_lockstep_decode: {e}"; return 1
    let m := m0.setCsr { m0.csr with misa := misaVal }
    for w in words do
      n := n + 1
      let bv := BitVec.ofNat 32 w
      let (rs, s2) := runM (ext_decode bv) st
      st := s2
      let a := RV32_Arch_Model.ext_decode m bv
      match rs with
      | .error e =>
        bad := bad + 1
        if bad ≤ 20 then IO.println s!"  {hex w} (misa.M={mOn}): Sail error {e}"
      | .ok i =>
        if ofSail i != some a then
          bad := bad + 1
          if bad ≤ 20 then IO.println s!"  {hex w} (misa.M={mOn}): sail={repr i} arch={repr a}"
  -- the compressed half-word 0
  let (rc, s3) := runM (ext_decode_compressed 0#16) st
  st := s3
  match rc with
  | .ok i =>
    if ofSail i != some (RV32_Arch_Model.ext_decode_compressed 0#16) then
      bad := bad + 1; IO.println s!"  compressed 0x0000: sail={repr i} arch={repr (RV32_Arch_Model.ext_decode_compressed 0#16)}"
  | .error e => bad := bad + 1; IO.println s!"  compressed 0x0000: Sail error {e}"
  if bad == 0 then
    IO.println s!"PASS lift_lockstep_decode: {n + 1} decodes the same ({words.size} words with misa.M on and off, seed {seed}; the compressed 0)"
    return 0
  IO.println s!"FAIL lift_lockstep_decode: {bad} of {n + 1} decodes differ"
  return 1

/-! ## A raw image on a platform given on the command line

`lift_lockstep image <bin>... [base:A] [plat:RB,RS,OB,OS,CB,CS] [reset:PC] [misa:V] [max:N] [fill:KiB]
[stop:trap]`: each file is a raw program image loaded at `base` (default 0x80000000). Two models run it
side by side on the platform `plat`, Sail's six memory-map registers (RAM base and size, ROM base and
size, CLINT base and size; default the configuration's, `Platform.lift`), a `Platform` value
(`RV32_Arch_Model/Machine.lean`):
- Sail's model from `startSeqOn plat reset misa` (`Sail_Oracle/Start.lean`: the platform registers set
  after `sail_model_init`, the reset pc `reset` (default `base`), `misa` written (default 0x40001104,
  the reset value), no HTIF, no `init_boot_requirements`), the first `fill` KiB of RAM from `base`
  zero, then the image;
- `RV32_Arch_Model` from `initOn plat misa reset none mem`, `mem` the image's bytes (0 elsewhere).

After the start and after every step, Sail's state is compared with `RV32_Arch_Model`'s (`diffs`, and the
bytes of the step's store). A run ends at the first difference, at `max` steps (default 10^6) or,
with `stop:trap`, after the first step that does not retire (`stepTraps`: a trap, an interrupt).
Numbers are decimal or `0x` hexadecimal. A test of the bridge on a platform other than the
configuration's, not a proof. A design repository runs it on its core's platform. -/

/-- A natural number, decimal or `0x` hexadecimal. -/
def parseNum (t : String) : Option Nat :=
  let hex (ds : List Char) : Option Nat :=
    if ds.isEmpty then none
    else ds.foldl (fun acc c => acc.bind fun n =>
      if '0' ≤ c ∧ c ≤ '9' then some (16 * n + (c.toNat - '0'.toNat))
      else if 'a' ≤ c ∧ c ≤ 'f' then some (16 * n + (c.toNat - 'a'.toNat + 10))
      else if 'A' ≤ c ∧ c ≤ 'F' then some (16 * n + (c.toNat - 'A'.toNat + 10))
      else none) (some 0)
  match t.toList with
  | '0' :: 'x' :: ds => hex ds
  | '0' :: 'X' :: ds => hex ds
  | _ => t.toNat?

/-- The platform of six numbers (RAM base, RAM size, ROM base, ROM size, CLINT base, CLINT size), each
below 2^34, with the two facts every `Platform` has (RAM ends at or below 2^32; the ROM ends at or below
2^32 or starts at or above it). -/
def platOf (v : List Nat) : Except String RV32_Arch_Model.Platform :=
  match v with
  | [rb, rs, ob, os, cb, cs] =>
    if [rb, rs, ob, os, cb, cs].any (· ≥ 2 ^ 34) then .error "plat: a value is not below 2^34"
    else
      let rb' := BitVec.ofNat 34 rb
      let rs' := BitVec.ofNat 34 rs
      let ob' := BitVec.ofNat 34 ob
      let os' := BitVec.ofNat 34 os
      if h1 : rb'.toNat + rs'.toNat ≤ 2 ^ 32 then
        if h2 : ob'.toNat + os'.toNat ≤ 2 ^ 32 ∨ 2 ^ 32 ≤ ob'.toNat then
          .ok { ram_base := rb', ram_size := rs', rom_base := ob', rom_size := os',
                clint_base := BitVec.ofNat 34 cb, clint_size := BitVec.ofNat 34 cs,
                ram_fits := h1, rom_fits := h2 }
        else .error "plat: the ROM crosses 2^32"
      else .error "plat: RAM ends above 2^32"
  | _ => .error "plat: takes six numbers"

/-- `RV32_Arch_Model`'s step from `m` does not retire: `run_hart_active` gives anything but a retirement (an
exception, an illegal instruction, a fetch fault, an interrupt). -/
def stepTraps (m : RV32_Arch_Model.Machine) : Bool :=
  match (RV32_Arch_Model.run_hart_active { m with minstret_increment := RV32_Arch_Model.should_inc_minstret m m.priv }).1 with
  | .Step_Execute .Retire_Success _ => false
  | _ => true

/-- One raw image on the platform `pl`: `(status, steps, line)`; status `SAME`, `DIFF` or `ERROR`. -/
def imageOne (name : String) (bytes : ByteArray) (base : Nat) (pl : RV32_Arch_Model.Platform) (reset misa : Nat)
    (fillKiB maxSteps : Nat) (stopTrap : Bool) : String × Nat × String := Id.run do
  let img : HDLProof.Run.Image := { segments := #[{ addr := base, bytes := bytes, memsz := bytes.size }], entry := base }
  let mut st ← match runM (LIFTRV32Sail.Sail_Oracle.startSeqOn pl (BitVec.ofNat 64 reset) (BitVec.ofNat 32 misa))
      (LIFTRV32Sail.Sail_Oracle.startStateAt base img fillKiB) with
    | (.ok (), s) => pure s
    | (.error e, _) => return ("ERROR", 0, s!"{name} ERROR start: {e}")
  let mut a := RV32_Arch_Model.initOn pl (BitVec.ofNat 32 misa) (BitVec.ofNat 32 reset) none (Fast_Arch_Proof.imageMem img)
  let d0 := diffs st a
  if !d0.isEmpty then
    return ("DIFF", 0, s!"{name} DIFF step=0 (after the start)\n" ++ "\n".intercalate d0.toList)
  let mut cnt := 0
  for k in [0:maxSteps] do
    let trapped := stepTraps a
    let fp := storeFootprint a
    -- Sail: one iteration of the oracle's loop (`try_step`, then `tick_clock` every second step)
    match runM (try_step cnt true) st with
    | (.error e, _) => return ("ERROR", k, s!"{name} ERROR step={k + 1}: Sail: {e}")
    | (.ok w, s1) =>
      if w then return ("DIFF", k, s!"{name} DIFF step={k + 1}: Sail waits")
      st := s1
    -- RV32_Arch_Model: its driver step (the same tick)
    match RV32_Arch_Model.driverStep a cnt with
    | none => return ("ERROR", k, s!"{name} ERROR step={k + 1}: RV32_Arch_Model stopped")
    | some (a', cnt') =>
      if cnt' == 0 then
        match runM (tick_clock ()) st with
        | (.error e, _) => return ("ERROR", k, s!"{name} ERROR step={k + 1} tick_clock: Sail: {e}")
        | (.ok _, s2) => st := s2
      a := a'
      cnt := cnt'
    let mut d := diffs st a
    if let some (ad, wd) := fp then
      for j in [0:wd] do
        let sb := sailByte st (ad + j)
        let ab := (a.mem (ad + j)).toNat
        if sb != ab then d := d.push (EngineLockstep.memLine (ad + j) "sail" sb "arch" ab)
    if !d.isEmpty then
      return ("DIFF", k + 1, s!"{name} DIFF step={k + 1}\n" ++ "\n".intercalate d.toList)
    if stopTrap && trapped then
      return ("SAME", k + 1, s!"{name} SAME steps={k + 1} (ends with a step that does not retire)")
  return ("SAME", maxSteps, s!"{name} SAME steps={maxSteps} (max)")

/-- `lift_lockstep image <bin>...`. -/
def image (paths : List String) (base : Nat) (pl : RV32_Arch_Model.Platform) (reset misa fillKiB maxSteps : Nat)
    (stopTrap : Bool) : IO UInt32 := do
  let mut bad := 0
  let mut same := 0
  let mut steps := 0
  for p in paths do
    let b ← IO.FS.readBinFile p
    let (st, k, line) := imageOne ((p.splitOn "/").getLast!) b base pl reset misa fillKiB maxSteps stopTrap
    IO.println line
    steps := steps + k
    if st == "SAME" then same := same + 1 else bad := bad + 1
  IO.println s!"lift_lockstep image: {paths.length} programs, {same} the same at every step, {bad} different; {steps} steps"
  return (if bad == 0 && !paths.isEmpty then 0 else 1)

/-- The options of `image`: `(base, platform, reset, misa, fill, max, stop:trap)`. -/
def imageOpts (os : List String) : Except String (Nat × RV32_Arch_Model.Platform × Nat × Nat × Nat × Nat × Bool) := do
  let mut base := 0x80000000
  let mut pl := RV32_Arch_Model.Platform.lift
  let mut reset : Option Nat := none
  let mut misa := 0x40001104
  let mut fill := 64
  let mut maxSteps := 1000000
  let mut stopTrap := false
  for o in os do
    let num (t : String) : Except String Nat := match parseNum t with
      | some n => .ok n
      | none => .error s!"bad value in {o}"
    match o.splitOn ":" with
    | ["base", v] => base ← num v
    | ["reset", v] => reset := some (← num v)
    | ["misa", v] => misa ← num v
    | ["fill", v] => fill ← num v
    | ["max", v] => maxSteps ← num v
    | ["stop", "trap"] => stopTrap := true
    | ["plat", v] => pl ← platOf (← (v.splitOn ",").mapM num)
    | _ => throw s!"unknown option {o}"
  if base ≥ 2 ^ 32 then throw "base: not below 2^32"
  return (base, pl, reset.getD base, misa, fill, maxSteps, stopTrap)

def usage : String :=
  "usage: lift_lockstep <elf> [max:N] [fill:KiB] | selftest | control | random [count:N] [steps:N] [seed:S] [body:N] | decode [count:N] [seed:S] | image <bin>... [base:A] [plat:RB,RS,OB,OS,CB,CS] [reset:PC] [misa:V] [max:N] [fill:KiB] [stop:trap]"

/-- `key:value` options with natural values. -/
def opts (args : List String) (keys : List String) : Except String (List (String × Nat)) := do
  let mut out := []
  for a in args do
    match a.splitOn ":" with
    | [k, v] =>
      unless keys.contains k do throw s!"unknown option {a}"
      match v.toNat? with
      | some n => out := (k, n) :: out
      | none => throw s!"bad value in {a}"
    | _ => throw s!"unknown option {a}"
  return out

def main (args : List String) : IO UInt32 := do
  let getOpt (os : List (String × Nat)) (k : String) (d : Nat) : Nat := (os.find? (·.1 == k)).map (·.2) |>.getD d
  match args with
  | ["selftest"] => selftest
  | ["control"] => control
  | "random" :: rest =>
    match opts rest ["count", "steps", "seed", "body"] with
    | .ok os => random (getOpt os "count" 100) (getOpt os "steps" 2000) (getOpt os "seed" 1) (getOpt os "body" 1000)
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
  | "image" :: rest =>
    let (os, paths) := rest.partition (fun a => (a.splitOn ":").length == 2)
    match imageOpts os with
    | .ok (base, pl, reset, misa, fill, maxSteps, stopTrap) => image paths base pl reset misa fill maxSteps stopTrap
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
  | "decode" :: rest =>
    match opts rest ["count", "seed"] with
    | .ok os => decode (getOpt os "count" 200000) (getOpt os "seed" 1)
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
  | path :: rest =>
    match opts rest ["max", "fill"] with
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
    | .ok os =>
      let b ← IO.FS.readBinFile path
      let img ← match HDLProof.Run.parseElf b with
        | .ok i => pure i
        | .error e => IO.eprintln s!"{path}: {e}"; return 2
      let o ← runIO ((path.splitOn "/").getLast!) img (HDLProof.Run.elfSymbol? b "tohost")
        (getOpt os "fill" 64) (getOpt os "max" 1000000)
      report o
      return (if o.status == "SAME" then 0 else 1)
  | [] => IO.eprintln usage; return 2

end LIFTRV32Sail.Lockstep

def main (args : List String) : IO UInt32 := LIFTRV32Sail.Lockstep.main args
