-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..13 and node i occupies 14+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def prGlueN_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.input 0 1
      , SourceDesc.input 1 1
      , SourceDesc.input 2 3
      , SourceDesc.input 3 1
      , SourceDesc.input 4 1
      , SourceDesc.input 5 3
      ]
    nodes    := #[
        { op := LGraphOp.Op_Sum 2, width := 2, deps := #[8, 11], origin := 56 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[13, 0], origin := 164 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[8, 1], origin := 228 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[10, 2], origin := 148 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[16, 3], origin := 1000000004 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[17, 18], origin := 32 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[11, 19, 15], origin := 36 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[8, 11], origin := 40 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[21, 4], origin := 224 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[22, 5], origin := 1000000007 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[17, 23], origin := 44 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[8, 9], origin := 48 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[25, 6], origin := 212 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[11, 12], origin := 20 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[27, 7], origin := 112 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[28, 26], origin := 28 }
      ]
    outputs  := #[
        { slot := 14, width := 2 }
      , { slot := 29, width := 1 }
      , { slot := 20, width := 3 }
      , { slot := 24, width := 3 }
      ]
    flops    := #[]
    memories := #[]
    clocks   := #[
        { name := "clock" }
      ]
  }
