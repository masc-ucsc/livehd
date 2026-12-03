/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# `Fast` against `Arch`, step by step

The harness of `fast_lockstep` (`tests/fast_lockstep.lean`). It runs `Fast` and `Arch` side by side
on one program, as `lift_lockstep` runs `Arch` and Sail (`Oracle/Lockstep.lean`), with no Sail.

Start: `Fast.load` (the program's pages, `Fast.init`) and `Arch.init` on a separate copy of the same
bytes. Steps: `Fast.step` and `Arch.driverStep` (which includes the clock). It stops when HTIF says
done, at `max` steps, or at the first difference.

Compared after every step (and after the start), `view` of `Fast`'s state against `Arch`'s:
- pc and nextPC, the 32 stored registers (x0 included: `Arch` keeps it, `Fast` keeps it in entry
  32), the privilege;
- every CSR, `minstret_increment`, the HTIF state, and the driver's tick count;
- the bytes the step can write (the bytes of the instruction's store, `Fast.footprint`).
At the end, every byte of every store, and every byte of the image and of the first 64 KiB of RAM
that `Fast` changed from its start value (reading `Arch`'s memory, a chain of closures, at every
address would dominate the run; a store `Fast` missed is caught at its step).

A run also counts the steps `Fast` took on its fast path.
-/
import HDLProof.Run.Image
import LIFTRVSail.Fast.Log

namespace LIFTRVSail.FastLockstep

open LIFTRVSail.Fast LIFTRV

/-- One step of `Fast`, and whether it took the fast path. -/
def stepK (m : M) : Option (M × Bool) :=
  match stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | .next pc x pages minstret mcycle mtime mip minc cnt k =>
    some (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, true)
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    some (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, false)
  | .stop .. => none

/-- `step` with the fast/slow flag dropped is `Fast.step`. -/
theorem stepK_map (m : M) : (stepK m).map Prod.fst = step m := by
  unfold stepK step
  cases stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k <;> rfl

def privN : Priv → Nat
  | .user => 0 | .supervisor => 1 | .machine => 3

def optN : Option (BitVec 34) → Nat
  | none => 2 ^ 40
  | some b => b.toNat

/-- The compared fields of `Arch`'s state and the driver's count. -/
def fields : Array (String × (Arch.Machine × Nat → Nat)) := Id.run do
  let mut fs : Array (String × (Arch.Machine × Nat → Nat)) := #[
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

/-- The fields that differ, as report lines. -/
def diffs (f a : Arch.Machine × Nat) : Array String := Id.run do
  let mut out := #[]
  for (name, g) in fields do
    let u := g f
    let v := g a
    if u != v then out := out.push s!"  {name} fast={hexW u 1} arch={hexW v 1}"
  return out

/-- The instruction at `a`'s pc, for reports. -/
def insnText (a : Arch.Machine) : String :=
  match Arch.fetch a with
  | .F_Base w => hexW w.toNat 8
  | .F_RVC h => s!"{hexW h.toNat 4} (16-bit)"
  | .F_Error _ x => s!"(fetch fault at {hexW x.toNat 8})"

/-- How a lockstep run ended. -/
structure Outcome where
  status   : String          -- SAME, DIFF, UNSUPPORTED
  line     : String
  details  : Array String := #[]
  verdict  : String := ""
  steps    : Nat := 0
  fast     : Nat := 0

def verdictOf (a : Arch.Machine) : String :=
  if a.htif.done then (if a.htif.exit_code == 0 then "PASS" else s!"FAIL({a.htif.exit_code.toNat})")
  else "RUNNING"

/-- `Arch`'s register function, read once into an array (a function built by `writeX` grows by one
closure per write). -/
def compactX (a : Arch.Machine) : Arch.Machine :=
  let arr : Array (BitVec 32) := Array.ofFn (n := 32) fun j => a.x j
  { a with x := fun j => arr[j.val]! }

/-- Run `Fast` from `m0` and `Arch` from `a0` in lockstep, for at most `maxSteps` steps. At the
end, the addresses `addrs` are compared where `Fast`'s byte is no longer `init`'s, besides every
store's. `perturb` changes `Fast`'s state after the given step (the harness's control). -/
def run (name : String) (m0 : M) (a0 : Arch.Machine) (init : LIFT.Mem) (addrs : Array Nat) (maxSteps : Nat)
    (perturb : Option (Nat × (M → M)) := none) : Outcome := Id.run do
  let mut m := m0
  let mut a := a0
  let mut n : Nat := 0
  let d0 := diffs (view m) (a, n)
  if !d0.isEmpty then
    return { status := "DIFF", line := s!"{name} DIFF step=0 (after the start)", details := d0 }
  let mut steps := 0
  let mut fast := 0
  let mut touched : Array Nat := #[]
  for i in [0:maxSteps] do
    if a.htif.done then break
    let pc := a.pc.toNat
    let insn := insnText a
    let fp := footprint a
    match stepK m, Arch.driverStep a n with
    | none, none =>
      let h := match Arch.fetch a with | .F_RVC h => h.toNat | _ => 0
      return { status := "UNSUPPORTED", steps, fast,
               line := s!"{name} UNSUPPORTED step={i + 1} pc={hexW pc 8} half={hexW h 4} (compressed; Arch models C at M4) fast={fast}" }
    | some _, none =>
      return { status := "DIFF", line := s!"{name} DIFF step={i + 1} pc={hexW pc 8} insn={insn}",
               details := #["  Fast stepped, Arch stopped (unsupported)"] }
    | none, some _ =>
      return { status := "DIFF", line := s!"{name} DIFF step={i + 1} pc={hexW pc 8} insn={insn}",
               details := #["  Fast stopped (unsupported), Arch stepped"] }
    | some (m', isFast), some (a', n') =>
      m := m'
      a := a'
      n := n'
      steps := steps + 1
      if isFast then fast := fast + 1
    if let some (k, f) := perturb then
      if i + 1 == k then m := f m
    if (i + 1) % 64 == 0 then a := compactX a
    let vm := view m
    let mut d := diffs vm (a, n)
    for addr in fp do
      touched := touched.push addr
      let u := (vm.1.mem addr).toNat
      let v := (a.mem addr).toNat
      if u != v then d := d.push s!"  mem[{hexW addr 8}] fast={hexW u 2} arch={hexW v 2}"
    if !d.isEmpty then
      return { status := "DIFF", line := s!"{name} DIFF step={i + 1} pc={hexW pc 8} insn={insn}", details := d }
  -- every byte of every store, and the bytes Fast changed
  let vm := view m
  let mut d := #[]
  let changed := addrs.filter fun addr => vm.1.mem addr != init addr
  for addr in touched ++ changed do
    let u := (vm.1.mem addr).toNat
    let v := (a.mem addr).toNat
    if u != v && d.size < 20 then d := d.push s!"  mem[{hexW addr 8}] fast={hexW u 2} arch={hexW v 2}"
  if !d.isEmpty then
    return { status := "DIFF", line := s!"{name} DIFF at the end (memory)", details := d }
  let v := verdictOf a
  return { status := "SAME", verdict := v, steps, fast,
           line := s!"{name} SAME steps={steps} verdict={v} minstret={a.csr.minstret.toNat} fast={fast}" }

/-- The addresses compared at the end: an image's bytes, and the first 64 KiB of RAM (the region
`lift_lockstep` fills with zeros for Sail). -/
def imageAddrs (img : HDLProof.Run.Image) : Array Nat := Id.run do
  let mut out := #[]
  for k in [0:65536] do out := out.push (0x80000000 + k)
  for seg in img.segments do
    for k in [0:seg.memsz] do out := out.push (seg.addr + k)
  return out

/-- `Arch`'s start memory: its own pages (not `Fast`'s), so `Fast`'s pages are never shared. -/
@[noinline] def archPagesIO (img : HDLProof.Run.Image) : IO Pages := pure (pagesOf img)

/-- `run` on an image, with HTIF at `tohost` when given. -/
def runImage (name : String) (img : HDLProof.Run.Image) (tohost : Option Nat) (maxSteps : Nat)
    (perturb : Option (Nat × (M → M)) := none) : IO Outcome := do
  let m0 := load img tohost
  let ap ← archPagesIO img
  let a0 := Arch.init (BitVec.ofNat 32 img.entry) (tohost.map (BitVec.ofNat 64 ·)) (viewMem ap)
  pure (run name m0 a0 (viewMem ap) (imageAddrs img) maxSteps perturb)

end LIFTRVSail.FastLockstep
