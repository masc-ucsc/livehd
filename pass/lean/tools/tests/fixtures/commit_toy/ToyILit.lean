-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..40 and node i occupies 41+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def toyI_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 2
      , SourceDesc.flopQ 1 1
      , SourceDesc.flopQ 2 2
      , SourceDesc.const 1 (0)
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 3 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 3 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 (0)
      , SourceDesc.const 2 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 (0)
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 1 ((-Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 (0)
      , SourceDesc.const 2 (0)
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 (0)
      , SourceDesc.input 2 1
      , SourceDesc.input 3 2
      , SourceDesc.input 1 2
      ]
    nodes    := #[
        { op := LGraphOp.Op_EQ, width := 1, deps := #[3, 1], origin := 316 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[38, 41], origin := 84 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[0, 4], origin := 396 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[39, 5], origin := 160 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[44, 6], origin := 700 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[2, 7], origin := 380 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[45, 8], origin := 1000000006 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[46, 47], origin := 100 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[39, 9], origin := 152 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[49, 48, 43], origin := 104 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[45, 10], origin := 1000000009 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[43, 51], origin := 112 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[49, 11], origin := 704 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[40, 12], origin := 364 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[53, 13], origin := 1000000013 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[54, 55], origin := 116 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[39], origin := 400 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[14, 57], origin := 404 }
      , { op := LGraphOp.Op_Or, width := 1, deps := #[49, 58], origin := 120 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[59, 15], origin := 708 }
      , { op := LGraphOp.Op_Sum 2, width := 3, deps := #[16, 0], origin := 344 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[61, 17], origin := 368 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[57, 62, 54], origin := 96 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[60, 18], origin := 1000000019 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[63, 64], origin := 128 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[39, 19], origin := 168 }
      , { op := LGraphOp.Op_Sum 2, width := 3, deps := #[20, 2], origin := 456 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[67, 21], origin := 476 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[66, 68, 22], origin := 136 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[1, 23], origin := 624 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[1, 46, 24], origin := 144 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[1, 43, 25], origin := 148 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[42, 26], origin := 712 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[59, 43, 63], origin := 192 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[66, 74, 27], origin := 240 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[73, 28], origin := 1000000030 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[75, 76], origin := 244 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[66, 77, 43], origin := 200 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[73, 29], origin := 1000000032 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[78, 79], origin := 204 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[42, 43, 80], origin := 224 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[66, 70, 30], origin := 248 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[42, 70, 82], origin := 220 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[66, 68, 46], origin := 208 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[73, 31], origin := 1000000035 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[84, 85], origin := 216 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[42, 46, 86], origin := 232 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[70, 32], origin := 1000000037 }
      ]
    outputs  := #[
        { slot := 72, width := 2 }
      , { slot := 71, width := 2 }
      , { slot := 88, width := 2 }
      , { slot := 33, width := 2 }
      , { slot := 50, width := 2 }
      , { slot := 39, width := 2 }
      , { slot := 2, width := 2 }
      , { slot := 69, width := 2 }
      , { slot := 59, width := 2 }
      , { slot := 56, width := 2 }
      , { slot := 49, width := 2 }
      , { slot := 66, width := 2 }
      , { slot := 65, width := 2 }
      , { slot := 52, width := 2 }
      , { slot := 44, width := 2 }
      , { slot := 34, width := 2 }
      , { slot := 35, width := 2 }
      , { slot := 36, width := 2 }
      , { slot := 42, width := 1 }
      , { slot := 37, width := 2 }
      ]
    flops    := #[
        { width := 2, din := 81, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 83, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 2, din := 87, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
