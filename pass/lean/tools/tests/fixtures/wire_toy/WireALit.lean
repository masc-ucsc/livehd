-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..21 and node i occupies 22+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def wireA_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 4
      , SourceDesc.flopQ 1 4
      , SourceDesc.flopQ 2 1
      , SourceDesc.const 4 ((Int.ofNat 7))
      , SourceDesc.const 4 ((Int.ofNat 8))
      , SourceDesc.const 4 ((Int.ofNat 7))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 4 ((Int.ofNat 1))
      , SourceDesc.const 4 ((Int.ofNat 7))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 4 ((Int.ofNat 8))
      , SourceDesc.const 4 ((Int.ofNat 8))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 5 ((Int.ofNat 1))
      , SourceDesc.const 3 ((Int.ofNat 4))
      , SourceDesc.const 4 ((Int.ofNat 7))
      , SourceDesc.const 4 (0)
      , SourceDesc.const 3 ((Int.ofNat 4))
      , SourceDesc.const 3 ((Int.ofNat 4))
      , SourceDesc.const 1 ((-Int.ofNat 1))
      , SourceDesc.input 1 1
      ]
    nodes    := #[
        { op := LGraphOp.Op_GetMask, width := 3, deps := #[1, 3], origin := 212 }
      , { op := LGraphOp.Op_GetMask, width := 1, deps := #[1, 4], origin := 152 }
      , { op := LGraphOp.Op_GetMask, width := 3, deps := #[0, 5], origin := 220 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[0], origin := 232 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[2, 25, 24], origin := 436 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[2, 6], origin := 412 }
      , { op := LGraphOp.Op_Sum 2, width := 4, deps := #[7, 22], origin := 204 }
      , { op := LGraphOp.Op_GetMask, width := 3, deps := #[28, 8], origin := 60 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[27, 9], origin := 1000000007 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[29, 30], origin := 432 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[31, 26], origin := 424 }
      , { op := LGraphOp.Op_ULT, width := 1, deps := #[1, 10], origin := 52 }
      , { op := LGraphOp.Op_ULT, width := 1, deps := #[0, 11], origin := 48 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[34, 33, 32], origin := 76 }
      , { op := LGraphOp.Op_MuxBool, width := 4, deps := #[2, 0, 1], origin := 428 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[36, 12], origin := 84 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[13, 2], origin := 316 }
      , { op := LGraphOp.Op_Sum 2, width := 5, deps := #[14, 0], origin := 336 }
      , { op := LGraphOp.Op_Sext, width := 4, deps := #[39, 15], origin := 356 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[0, 16], origin := 92 }
      , { op := LGraphOp.Op_MuxBool, width := 4, deps := #[41, 40, 17], origin := 100 }
      , { op := LGraphOp.Op_Sext, width := 4, deps := #[0, 18], origin := 384 }
      , { op := LGraphOp.Op_Or, width := 1, deps := #[21, 38], origin := 80 }
      , { op := LGraphOp.Op_MuxBool, width := 4, deps := #[44, 43, 42], origin := 124 }
      , { op := LGraphOp.Op_Sext, width := 4, deps := #[1, 19], origin := 400 }
      , { op := LGraphOp.Op_MuxBool, width := 4, deps := #[44, 46, 43], origin := 128 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[44, 27, 20], origin := 132 }
      ]
    outputs  := #[
        { slot := 37, width := 3 }
      , { slot := 23, width := 1 }
      , { slot := 22, width := 3 }
      , { slot := 35, width := 1 }
      , { slot := 38, width := 1 }
      , { slot := 2, width := 1 }
      , { slot := 2, width := 1 }
      ]
    flops    := #[
        { width := 4, din := 45, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 4, din := 47, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 48, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
