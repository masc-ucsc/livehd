-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..32 and node i occupies 33+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def prE2_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 2
      , SourceDesc.flopQ 1 1
      , SourceDesc.flopQ 2 1
      , SourceDesc.flopQ 3 3
      , SourceDesc.flopQ 4 3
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
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 3 (0)
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.input 3 1
      , SourceDesc.input 2 3
      , SourceDesc.input 1 1
      ]
    nodes    := #[
        { op := LGraphOp.Op_ULT, width := 1, deps := #[0, 5], origin := 32 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[0], origin := 296 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[30, 6], origin := 800 }
      , { op := LGraphOp.Op_Sum 1, width := 3, deps := #[0, 7], origin := 268 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[36, 8], origin := 468 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[0, 9], origin := 464 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[34, 38, 37], origin := 124 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[35, 10], origin := 1000000006 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[39, 40], origin := 132 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[34, 11], origin := 796 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[12, 0], origin := 52 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[43, 38, 13], origin := 188 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[42, 14], origin := 1000000011 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[44, 45], origin := 196 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[34, 15, 46], origin := 204 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[30, 47, 41], origin := 156 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[32, 16], origin := 592 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[1, 17], origin := 628 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[18, 34], origin := 812 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[30, 51], origin := 856 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[30, 19], origin := 860 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[34, 53], origin := 828 }
      , { op := LGraphOp.Op_Or, width := 1, deps := #[54, 52], origin := 872 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[2, 20], origin := 352 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[30, 34], origin := 808 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[55], origin := 873 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[58, 49, 50], origin := 874 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[57], origin := 875 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[60, 59, 56], origin := 140 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[21, 43], origin := 836 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[54, 62], origin := 840 }
      , { op := LGraphOp.Op_Or, width := 1, deps := #[51, 63], origin := 844 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[64], origin := 876 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[65, 49, 56], origin := 877 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[57], origin := 878 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[67, 66, 22], origin := 136 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[4, 23], origin := 420 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[3, 24], origin := 376 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[34, 70, 69], origin := 116 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[35, 25], origin := 1000000023 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[71, 72], origin := 120 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[31, 26], origin := 380 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[34, 74, 70], origin := 92 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[30, 75, 73], origin := 152 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[34, 69, 27], origin := 108 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[35, 28], origin := 1000000027 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[77, 78], origin := 112 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[43, 69, 74], origin := 176 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[42, 29], origin := 1000000029 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[80, 81], origin := 180 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[34, 69, 82], origin := 232 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[30, 83, 79], origin := 144 }
      ]
    outputs  := #[
        { slot := 1, width := 1 }
      , { slot := 3, width := 3 }
      , { slot := 34, width := 1 }
      , { slot := 33, width := 1 }
      ]
    flops    := #[
        { width := 2, din := 48, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 61, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 68, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 76, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 84, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
