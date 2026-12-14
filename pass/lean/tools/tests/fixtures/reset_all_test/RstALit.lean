-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..10 and node i occupies 11+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def rstA_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQAsync 0 3 2 (0) true
      , SourceDesc.flopQAsync 1 3 2 ((-Int.ofNat 3)) true
      , SourceDesc.flopQAsync 2 1 2 (0) true
      , SourceDesc.const 4 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 ((-Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.input 2 1
      , SourceDesc.input 1 1
      ]
    nodes    := #[
        { op := LGraphOp.Op_Sum 2, width := 4, deps := #[0, 3], origin := 112 }
      , { op := LGraphOp.Op_MuxBool, width := 4, deps := #[10, 0, 11], origin := 216 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[12, 4], origin := 80 }
      , { op := LGraphOp.Op_Xor, width := 3, deps := #[0, 1], origin := 44 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[10, 1, 14], origin := 212 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[15, 5], origin := 76 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[2, 6], origin := 168 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[10, 17, 7], origin := 72 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[9, 8], origin := 140 }
      ]
    outputs  := #[
        { slot := 1, width := 3 }
      , { slot := 0, width := 3 }
      , { slot := 2, width := 1 }
      ]
    flops    := #[
        { width := 3, din := 13, enable := none, resetPin := some 19, resetValue := (0), resetActiveLow := true, clock := 0, asyncReset := true }
      , { width := 3, din := 16, enable := none, resetPin := some 19, resetValue := ((-Int.ofNat 3)), resetActiveLow := true, clock := 0, asyncReset := true }
      , { width := 1, din := 18, enable := none, resetPin := some 19, resetValue := (0), resetActiveLow := true, clock := 0, asyncReset := true }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
