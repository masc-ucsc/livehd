-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..33 and node i occupies 34+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def prE2m_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 2
      , SourceDesc.flopQ 1 1
      , SourceDesc.flopQ 2 1
      , SourceDesc.flopQ 3 3
      , SourceDesc.flopQ 4 3
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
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
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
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
        { op := LGraphOp.Op_ULT, width := 1, deps := #[0, 5], origin := 16 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[0], origin := 32 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[4, 6], origin := 304 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[3, 7], origin := 300 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[8, 0], origin := 44 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[38, 37, 36], origin := 40 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[2, 9], origin := 328 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[1, 10], origin := 324 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[38, 41, 40], origin := 48 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[31, 11], origin := 796 }
      , { op := LGraphOp.Op_Sum 1, width := 3, deps := #[0, 12], origin := 280 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[44, 13], origin := 468 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[0, 14], origin := 464 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[35, 46, 45], origin := 112 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[43, 15], origin := 1000000011 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[47, 48], origin := 120 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[35, 16], origin := 792 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[0, 17], origin := 28 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[51, 46, 18], origin := 176 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[50, 19], origin := 1000000016 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[52, 53], origin := 184 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[35, 20, 54], origin := 192 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[31, 55, 49], origin := 144 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[33, 21], origin := 592 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[31, 22], origin := 856 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[35, 58], origin := 860 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[35, 23], origin := 808 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[31, 60], origin := 852 }
      , { op := LGraphOp.Op_Or, width := 1, deps := #[61, 59], origin := 868 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[31, 35], origin := 804 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[62], origin := 869 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[64, 57, 41], origin := 870 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[63], origin := 871 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[66, 65, 40], origin := 128 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[51, 24], origin := 832 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[68, 59], origin := 836 }
      , { op := LGraphOp.Op_Or, width := 1, deps := #[60, 69], origin := 840 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[70], origin := 872 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[71, 57, 40], origin := 873 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[63], origin := 874 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[73, 72, 25], origin := 124 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[35, 37, 36], origin := 104 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[43, 26], origin := 1000000024 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[75, 76], origin := 108 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[32, 27], origin := 384 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[35, 78, 37], origin := 80 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[31, 79, 77], origin := 140 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[35, 36, 28], origin := 96 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[43, 29], origin := 1000000028 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[81, 82], origin := 100 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[51, 36, 78], origin := 164 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[50, 30], origin := 1000000030 }
      , { op := LGraphOp.Op_And, width := 3, deps := #[84, 85], origin := 168 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[35, 36, 86], origin := 220 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[31, 87, 83], origin := 132 }
      ]
    outputs  := #[
        { slot := 42, width := 1 }
      , { slot := 39, width := 3 }
      , { slot := 35, width := 1 }
      , { slot := 34, width := 1 }
      ]
    flops    := #[
        { width := 2, din := 56, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 67, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 74, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 80, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 88, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
