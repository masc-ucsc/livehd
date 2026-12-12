-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..16 and node i occupies 17+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def prGlue_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.input 0 1
      , SourceDesc.input 1 1
      , SourceDesc.input 2 3
      , SourceDesc.input 3 1
      , SourceDesc.input 4 1
      , SourceDesc.input 5 3
      ]
    nodes    := #[
        { op := LGraphOp.Op_Sum 2, width := 2, deps := #[11, 14], origin := 48 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[16, 0], origin := 136 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[11, 1], origin := 172 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[13, 2], origin := 120 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[19, 3], origin := 1000000004 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[20, 21], origin := 28 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[14, 22, 18], origin := 32 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[15, 4], origin := 160 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[12, 5], origin := 108 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[11, 6, 25], origin := 36 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[14, 26, 24], origin := 40 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[11, 14], origin := 20 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[28, 7], origin := 176 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[29, 8], origin := 1000000010 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[20, 30], origin := 44 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[28, 9, 25], origin := 24 }
      ]
    outputs  := #[
        { slot := 17, width := 2 }
      , { slot := 27, width := 1 }
      , { slot := 32, width := 1 }
      , { slot := 10, width := 1 }
      , { slot := 23, width := 3 }
      , { slot := 31, width := 3 }
      ]
    flops    := #[]
    memories := #[]
    clocks   := #[
        { name := "clock" }
      ]
  }
