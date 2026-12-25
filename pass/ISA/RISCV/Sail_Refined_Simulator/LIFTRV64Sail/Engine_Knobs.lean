/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the engine knobs (`lift_run64 engine:<spelling>`)

RV32's `Engine_Knobs.lean`, copied for RV64 with the same words, parser, canonical names and checks (RV32's file
imports RV32's instruction codes, and through them RV32's whole engine, which `lift_run64` does not link). The
engines are composed of two knobs, as the RTL engines are of theirs (`Knobs`, `pass/lean/tools/formats/engine.md`
§2):

| knob | default | words | what it selects |
|---|---|---|---|
| `code` | `.hand` | `fast` (`.hand`), `generated` | the instruction code: `Fast_Engine`'s hand-written arms, or the functions generated from the `ISem` terms (`Instruction_Code/Code_Knob.lean`) |
| `dispatch` | `.step` | `step`, `cache`, `block` | fetch and decode every step (`Step_Dispatch`), a decode cache keyed by the physical pc (`Cache_Dispatch`), or basic blocks over the decode cache (`Block_Dispatch`) |

- `Knobs.apply? kn word` applies one knob word (`none` when `word` is not one).
- `Knobs.parse spelling` applies the words of a spelling, joined by `+`, in order, to the defaults; a
  later word overrides an earlier one of the same knob, as `Knobs.parse` does on the RTL side. So
  `fast+cache`, `cache` and `fast+step+cache` are the same knobs.
- `Knobs.name kn` is the canonical spelling: the code's word, then `+cache` or `+block` (nothing for
  `step`). It is the name of the engine, and `lift_run64` lists the six (`Knobs.all`).
-/
import LIFTRV64Sail.Instruction_Code.Code_Knob

namespace LIFTRV64Sail

open Instruction_Code

/-- The dispatch of an engine: fetch and decode every step (`step`), a decode cache (`cache`), or
basic blocks over the decode cache (`block`). -/
inductive DispatchKnob where
  | step
  | cache
  | block
  deriving DecidableEq, Repr, Inhabited

/-- An engine's knobs. The defaults are `fast`: the hand-written arms, fetching and decoding every
step. -/
structure Knobs where
  code     : CodeKnob     := .hand
  dispatch : DispatchKnob := .step
  deriving DecidableEq, Repr, Inhabited

/-- An instruction code's knob word. -/
def Instruction_Code.CodeKnob.word : CodeKnob → String
  | .hand => "fast"
  | .generated => "generated"

/-- A dispatch's knob word. -/
def DispatchKnob.word : DispatchKnob → String
  | .step => "step"
  | .cache => "cache"
  | .block => "block"

/-- One knob word applied to `kn`; `none` when `word` is not a knob word. -/
def Knobs.apply? (kn : Knobs) (word : String) : Option Knobs :=
  match word with
  | "fast" => some { kn with code := .hand }
  | "generated" => some { kn with code := .generated }
  | "step" => some { kn with dispatch := .step }
  | "cache" => some { kn with dispatch := .cache }
  | "block" => some { kn with dispatch := .block }
  | _ => none

/-- The knobs a spelling selects: its words, joined by `+`, applied in order to the defaults; `none`
when a word is not a knob word. -/
def Knobs.parse (spelling : String) : Option Knobs :=
  (spelling.splitOn "+").foldlM Knobs.apply? {}

/-- The canonical spelling of `kn`, the name of its engine. -/
def Knobs.name (kn : Knobs) : String :=
  match kn.dispatch with
  | .step => kn.code.word
  | d => kn.code.word ++ "+" ++ d.word

/-- Every combination of the knobs. -/
def Knobs.all : List Knobs :=
  [⟨.hand, .step⟩, ⟨.generated, .step⟩, ⟨.hand, .cache⟩, ⟨.generated, .cache⟩, ⟨.hand, .block⟩,
    ⟨.generated, .block⟩]

#guard Knobs.parse "fast" = some {}
#guard Knobs.parse "fast+cache" = some ⟨.hand, .cache⟩
#guard Knobs.parse "cache" = some ⟨.hand, .cache⟩
#guard Knobs.parse "block" = some ⟨.hand, .block⟩
#guard Knobs.parse "generated+block" = some ⟨.generated, .block⟩
#guard Knobs.parse "fast+cache+block" = some ⟨.hand, .block⟩
#guard Knobs.parse "generated+cache+step" = some ⟨.generated, .step⟩
#guard Knobs.parse "nope" = none
#guard Knobs.parse "arch" = none
-- the words removed with the deprecated aliases (2026-12-12) are not knob words
#guard Knobs.parse "gen" = none
#guard Knobs.parse "cached" = none
#guard Knobs.parse "" = none
#guard Knobs.parse "fast+" = none
#guard Knobs.all.map Knobs.name =
  ["fast", "generated", "fast+cache", "generated+cache", "fast+block", "generated+block"]

end LIFTRV64Sail
