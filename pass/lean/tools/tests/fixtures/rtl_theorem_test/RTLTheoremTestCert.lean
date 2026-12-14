-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..3 and node i occupies 4+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

namespace LIFT.RTLTheoremTest

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def ctrS_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 4
      , SourceDesc.const 5 ((Int.ofNat 1))
      , SourceDesc.const 3 ((Int.ofNat 4))
      , SourceDesc.const 1 ((Int.ofNat 1))
      ]
    nodes    := #[
        { op := LGraphOp.Op_Sum 2, width := 5, deps := #[0, 1], origin := 44 }
      , { op := LGraphOp.Op_Sext, width := 4, deps := #[4, 2], origin := 60 }
      ]
    outputs  := #[
        { slot := 0, width := 4 }
      , { slot := 3, width := 1 }
      ]
    flops    := #[
        { width := 4, din := 5, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }

end LIFT.RTLTheoremTest
