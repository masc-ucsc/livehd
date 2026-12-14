-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..4 and node i occupies 5+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def wireAS_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 3
      , SourceDesc.const 4 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      ]
    nodes    := #[
        { op := LGraphOp.Op_Sum 2, width := 4, deps := #[0, 1], origin := 44 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[5, 2], origin := 60 }
      ]
    outputs  := #[
        { slot := 3, width := 1 }
      , { slot := 0, width := 3 }
      , { slot := 4, width := 1 }
      ]
    flops    := #[
        { width := 3, din := 6, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
