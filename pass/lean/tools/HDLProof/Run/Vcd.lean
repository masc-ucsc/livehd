/-
# A VCD writer in `lhd sim`'s layout

`cert_run vcd:<file>` writes its VCD here, in the layout `lhd sim`'s replay writes (`vcd_begin`,
`vcd_sample` in `sim/runtime/lhd_sim_llvm_rt.cpp`), which `sim/formats/vcd.md` documents for both:

* `$date`, `$version` and `$timescale 1ns` lines, then one outer scope (`top`: a run has no
  testbench variable to name it);
* the clock variables first, then the variables in the order given; a name's dots open nested
  scopes (`s.r` is `r` in scope `s`), closed and reopened as the order needs;
  `$var wire <w> <id> <leaf>[<w-1>:0] $end` (no range at width 1), ids by `vcdId`;
* cycle `k` at time `#10k`: the first sample's values inside `$dumpvars ... $end`, each clock that
  fires `1` at `#10k` and `0` at `#10k+5`, a value written only when it changed, `x` when unknown.

What is sampled, and when, is the caller's: `cert_run` gives the inputs, the outputs and the
flops after the edge, as `lhd sim` does (`formats/run.md`).
-/

namespace HDLProof
namespace Run

structure Vcd where
  h        : IO.FS.Handle
  /-- each variable's width, in the order given to `create` (the clocks are not variables here) -/
  widths   : Array Nat
  ids      : Array String
  clockIds : Array String
  /-- the text last written for each variable -/
  last     : IO.Ref (Array (Option String))
  started  : IO.Ref Bool

/-- `lhd sim`'s variable id (`vcd_id`): base 90 from `!`, low digit first. -/
partial def vcdId (n : Nat) : String :=
  let c := (Char.ofNat (33 + n % 90)).toString
  if n < 90 then c else c ++ vcdId (n / 90)

def binStr (w v : Nat) : String :=
  String.ofList ((List.range w).reverse.map fun i => if (v >>> i) % 2 == 1 then '1' else '0')

/-- A value as the VCD writes it: `0`/`1` at width 1, `b<w bits>` wider; `x`/`bx` when unknown. -/
def vcdValue (w : Nat) : Option Nat → String
  | some v => if w ≤ 1 then toString (v % 2) else "b" ++ binStr w v
  | none   => if w ≤ 1 then "x" else "bx"

/-- Open a VCD: `version` for the `$version` line, the clock names (1-bit variables), then the
variables `(name, width)` in order. -/
def Vcd.create (path version : String) (clocks : Array String) (vars : Array (String × Nat)) :
    IO Vcd := do
  let h ← IO.FS.Handle.mk path .write
  let mut out := s!"$date cert_run $end\n$version {version} $end\n$timescale 1ns $end\n"
  out := out ++ "$scope module top $end\n"
  let mut n := 0
  let mut clockIds : Array String := #[]
  for c in clocks do
    clockIds := clockIds.push (vcdId n)
    out := out ++ s!"$var wire 1 {vcdId n} {c} $end\n"
    n := n + 1
  let mut opened : Array String := #[]
  let mut ids : Array String := #[]
  for (nm, w) in vars do
    let parts := (nm.splitOn ".").toArray
    let scopes := parts.pop
    let mut common := 0
    while common < opened.size && common < scopes.size && opened[common]! == scopes[common]! do
      common := common + 1
    while opened.size > common do
      out := out ++ "$upscope $end\n"
      opened := opened.pop
    for k in [common:scopes.size] do
      out := out ++ s!"$scope module {scopes[k]!} $end\n"
      opened := opened.push scopes[k]!
    let id := vcdId n
    n := n + 1
    ids := ids.push id
    let range := if w > 1 then s!"[{w - 1}:0]" else ""
    out := out ++ s!"$var wire {max w 1} {id} {parts.back!}{range} $end\n"
  for _ in opened do
    out := out ++ "$upscope $end\n"
  out := out ++ "$upscope $end\n$enddefinitions $end\n"
  h.putStr out
  return { h, widths := vars.map (·.2), ids, clockIds,
           last := ← IO.mkRef (Array.replicate vars.size none), started := ← IO.mkRef false }

/-- Cycle `cycle`'s sample: which clocks fire (`fired[i]` for clock `i`; a clock with no entry
fires) and each variable's value (`none`, or no entry: unknown). -/
def Vcd.sample (v : Vcd) (cycle : Nat) (fired : Array Bool) (vals : Array (Option Nat)) :
    IO Unit := do
  let first := !(← v.started.get)
  let mut out := s!"#{cycle * 10}\n"
  if first then out := out ++ "$dumpvars\n"
  for i in [0:v.clockIds.size] do
    if fired[i]?.getD true then out := out ++ s!"1{v.clockIds[i]!}\n"
    else if first then out := out ++ s!"0{v.clockIds[i]!}\n"
  let mut last ← v.last.get
  for k in [0:v.ids.size] do
    let w := v.widths[k]!
    let s := vcdValue w (vals[k]?.getD none)
    if last[k]! != some s then
      out := out ++ (if w > 1 then s!"{s} {v.ids[k]!}\n" else s!"{s}{v.ids[k]!}\n")
      last := last.set! k (some s)
  v.last.set last
  if first then out := out ++ "$end\n"
  out := out ++ s!"#{cycle * 10 + 5}\n"
  for i in [0:v.clockIds.size] do
    if fired[i]?.getD true then out := out ++ s!"0{v.clockIds[i]!}\n"
  v.h.putStr out
  v.started.set true

end Run
end HDLProof
