/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine`: loading a program, and the commit log

`load` puts a program image into pages (`pagesOf`: RV32's loader, `writeBytesFrom` over the segments, bytes at and
above 2^32 dropped) and starts `Fast_Engine` from `lift_run64`'s start machine (`Run.start`: Sail's reset on the
image, HTIF at `tohost`), with the image's memory (`Run.memOfImage`) at and above 2^32. Its view is the start
machine, with the tick count 0, once the two loaders are shown to agree below 2^32 (both write the segments' bytes
in order).

`commitLine m m'` is the commit-log line of the step from `m` to `m'`: `lift_run64`'s line (`Run.commitLine`,
`formats/commit_log.md`, "RV64") on the view before the step, Sail's step result there (`RV64_Arch_Model.try_step`, the
result the driver step returns), and the view after the step. So the `fast` engine's log is the `arch` engine's text
whenever its views are `RV64_Arch_Model`'s states. `logRun` writes it one step at a time (`run m 1`).
-/
import HDLProof.Run.Image
import LIFTRV64Sail.Fast_Engine.Step

namespace LIFTRV64Sail.Fast_Engine

open LIFTRV LIFTRV32Sail.Fast_Engine

/-- The pages holding a program image (bytes at or above 2^32 are dropped). -/
def pagesOf (img : HDLProof.Run.Image) : Pages := Id.run do
  let mut p := emptyPages
  for seg in img.segments do
    p := writeBytesFrom p seg.addr seg.bytes seg.memsz
  return p

/-- The start state for a program image, with HTIF at `tohost` when given: `lift_run64`'s start machine
(`Run.start`), its memory below 2^32 in pages and at and above 2^32 the image's memory; with a core profile's
settings (Sail's by default). -/
def load (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : RV64_Arch_Model.Profile64 := {}) : M :=
  ofArch (pagesOf img) (Run.memOfImage img) (Run.start img tohost prof) 0

/-- The log line of the step from `m` to `m'`, if it has one: `lift_run64`'s line on the views. -/
def commitLine (m m' : M) : Option String :=
  Run.commitLine (view m).1 (RV64_Arch_Model.try_step (view m).1).1 (view m').1

/-- Run at most `n` steps one at a time (`run m 1`), with each step's commit-log line handed to `emit`. -/
partial def logRun (emit : String → IO Unit) (m : M) (n : Nat) : IO (M × Stop × Nat) := do
  let mut m := m
  let mut left := n
  while true do
    if left == 0 then return (m, .fuel, 0)
    if m.k.hot.done then return (m, .done, left)
    let (m', _, _) := run m 1
    if let some l := commitLine m m' then emit l
    m := m'
    left := left - 1
  return (m, .fuel, left)

end LIFTRV64Sail.Fast_Engine
