/-
# The original DCERT1 grammar and admission refusals, with their REASONS

`CertLoad.lean` carried these as `#guard rejects "..."` until 2026-11-30, which
confirmed that a malformed input is refused but not WHY. A wrong-magic rejection discharges
nothing about the body: every one of these must refuse for its own reason, and
this file prints the reason the parser actually gives so that can be read
rather than assumed.

The ADMISSION refusals are separate from the GRAMMAR ones. A file can parse
perfectly and still be refused by `SupportedByProjection`, and the `wide`
fixture is exactly that case -- it parses, and then `asyncOK` refuses it
because DCERT1 cannot carry `FlopDesc.asyncReset` and simulating it as `false`
would be a different design.
-/

import LeanSemanticPrimitives.Projection.CertLoad
import LeanSemanticPrimitives.Compiler.CertIOV1

open Compiler Compiler.CertIO.V1 Projection

/-- A design exercising every record shape DCERT1 v1 can express: all six
source tags, a payload-carrying operator, both flop option fields present and
absent, and a memory. -/
def wideD : DesignCert where
  sources  := #[.input 0 4, .const 4 (-3), .flopQ 0 4,
                .flopQAsync 1 4 2 7 true, .memImg 0 2 4, .memConst 2 4 #[0, 1, 2, 3]]
  nodes    := #[{ op := .Op_Sum 1, width := 4, deps := #[0, 1], origin := 9 },
                { op := .Op_MuxBool, width := 4, deps := #[0, 1, 2] },
                { op := .Op_Not, width := 4, deps := #[6] }]
  outputs  := #[{ slot := 7, width := 4 }, { slot := 8, width := 2 }]
  flops    := #[{ width := 4, din := 6, enable := none, resetPin := none,
                  resetValue := 0, resetActiveLow := false },
                { width := 4, din := 7, enable := some 0, resetPin := some 1,
                  resetValue := 5, resetActiveLow := true }]
  memories := #[{ aw := 2, dw := 4, nextImg := 8 }]

def reasonOf (s : String) : String :=
  match parseCert s.toUTF8 with
  | .ok _    => "ACCEPTED"
  | .error e => e

def show1 (label input : String) : IO Unit :=
  IO.println s!"  {label}: {reasonOf input}"

def main : IO Unit := do
  IO.println "GRAMMAR refusals (each must refuse, and the reason is printed):"
  show1 "empty (no magic)          " ""
  show1 "wrong magic DCERX1        " "DCERX1\n0 0 0 0 0\n"
  show1 "truncated, no counts      " "DCERT1\n"
  show1 "missing nodes count       " "DCERT1\n1\n0 0 4\n0\n0\n0\n"
  show1 "unknown opcode 99         " "DCERT1\n0\n1\n99 0 4 0 7\n0\n0\n0\n"
  show1 "trailing garbage          " "DCERT1\n0\n0\n0\n0\n0\n7\n"
  show1 "source count > records    " "DCERT1\n2\n0 0 4\n0\n0\n0\n0\n"
  show1 "unknown source tag 9      " "DCERT1\n1\n9 0 4\n0\n0\n0\n0\n"
  IO.println "and the minimal well-formed file:"
  show1 "minimal valid             " "DCERT1\n0\n0\n0\n0\n0\n"
  IO.println ""
  IO.println "ADMISSION, per field, on the three emitted fixtures:"
  for (nm, D) in [("tiny", Projection.Acceptance.tinyD),
                  ("seq",  Projection.Acceptance.seqD),
                  ("wide", wideD)] do
    let r := CertLoad.supportReport D
    IO.println s!"  {nm}: wf {r.wf} memFree {r.memFree} sources {r.sources} \
ops {r.ops} arities {r.arities} flopClocks {r.flopClocks} | ALL {r.allOK}"
