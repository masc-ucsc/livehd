-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..23 and node i occupies 24+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def prEn_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 2
      , SourceDesc.flopQ 1 3
      , SourceDesc.flopQ 2 3
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 3 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((-Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 3 (0)
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.input 3 1
      , SourceDesc.input 2 3
      ]
    nodes    := #[
        { op := LGraphOp.Op_ULT, width := 1, deps := #[0, 3], origin := 24 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[0], origin := 216 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[22, 4], origin := 552 }
      , { op := LGraphOp.Op_Sum 1, width := 3, deps := #[0, 5], origin := 188 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[27, 6], origin := 280 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[0, 7], origin := 276 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[25, 29, 28], origin := 68 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[26, 8], origin := 1000000006 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[30, 31], origin := 76 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[25, 9], origin := 548 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[0, 10], origin := 44 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[34, 29, 11], origin := 108 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[33, 12], origin := 1000000011 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[35, 36], origin := 116 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[25, 13, 37], origin := 124 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[22, 38, 32], origin := 88 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[2, 14], origin := 264 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[1, 15], origin := 496 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[25, 41, 40], origin := 140 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[26, 16], origin := 1000000016 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[42, 43], origin := 160 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[23, 17], origin := 360 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[25, 45, 41], origin := 144 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[22, 46, 44], origin := 84 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[25, 40, 18], origin := 64 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[26, 19], origin := 1000000020 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[48, 49], origin := 104 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[34, 40, 45], origin := 92 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[33, 20], origin := 1000000022 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[51, 52], origin := 96 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[25, 40, 53], origin := 132 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[22, 54, 50], origin := 80 }
      ]
    outputs  := #[
        { slot := 21, width := 1 }
      , { slot := 1, width := 3 }
      , { slot := 25, width := 1 }
      , { slot := 24, width := 1 }
      ]
    flops    := #[
        { width := 2, din := 39, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 47, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 55, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
