-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..8 and node i occupies 9+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def rstC_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQAsync 0 3 2 (0) true
      , SourceDesc.flopQ 1 3
      , SourceDesc.const 4 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.input 2 1
      , SourceDesc.input 1 1
      , SourceDesc.input 3 3
      ]
    nodes    := #[
        { op := LGraphOp.Op_Sum 2, width := 4, deps := #[0, 2], origin := 84 }
      , { op := LGraphOp.Op_MuxBool, width := 4, deps := #[7, 0, 9], origin := 172 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[10, 3], origin := 60 }
      , { op := LGraphOp.Op_Xor, width := 3, deps := #[8, 1], origin := 36 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[7, 1, 12], origin := 168 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[13, 4], origin := 56 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[6, 5], origin := 112 }
      ]
    outputs  := #[
        { slot := 1, width := 3 }
      , { slot := 0, width := 3 }
      ]
    flops    := #[
        { width := 3, din := 11, enable := none, resetPin := some 15, resetValue := (0), resetActiveLow := true, clock := 0, asyncReset := true }
      , { width := 3, din := 14, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
