-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..50 and node i occupies 51+i.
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
      , SourceDesc.flopQ 3 2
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
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 2 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 3 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 1))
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
      , SourceDesc.const 3 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 (0)
      , SourceDesc.const 2 (0)
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 (0)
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
        { op := LGraphOp.Op_EQ, width := 1, deps := #[4, 1], origin := 396 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[48, 51], origin := 112 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[0, 5], origin := 504 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[49, 6], origin := 200 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[54, 7], origin := 828 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[3, 8], origin := 488 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[55, 9], origin := 1000000006 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[56, 57], origin := 136 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[49, 10], origin := 160 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[59, 58, 53], origin := 140 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[55, 11], origin := 1000000009 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[53, 61], origin := 144 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[59, 12], origin := 832 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[50, 13], origin := 444 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[63, 14], origin := 1000000013 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[64, 65], origin := 148 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[49, 15], origin := 208 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[16, 67], origin := 152 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[67, 53, 17], origin := 156 }
      , { op := LGraphOp.Op_Ror, width := 1, deps := #[49], origin := 464 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[18, 70], origin := 468 }
      , { op := LGraphOp.Op_Or, width := 1, deps := #[59, 71], origin := 168 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[72, 19], origin := 836 }
      , { op := LGraphOp.Op_Sum 2, width := 3, deps := #[20, 0], origin := 424 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[74, 21], origin := 448 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[70, 75, 64], origin := 124 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[73, 22], origin := 1000000022 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[76, 77], origin := 176 }
      , { op := LGraphOp.Op_Sum 2, width := 3, deps := #[23, 3], origin := 572 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[79, 24], origin := 592 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[67, 80, 25], origin := 184 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[1, 26], origin := 736 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[1, 56, 27], origin := 192 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[1, 53, 28], origin := 196 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[52, 29], origin := 840 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[72, 53, 76], origin := 240 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[67, 86, 30], origin := 292 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[85, 31], origin := 1000000032 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[87, 88], origin := 296 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[67, 89, 53], origin := 248 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[85, 32], origin := 1000000034 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[90, 91], origin := 252 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[52, 53, 92], origin := 280 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[67, 82, 33], origin := 300 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[52, 82, 94], origin := 268 }
      , { op := LGraphOp.Op_Sum 2, width := 3, deps := #[34, 2], origin := 452 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[52, 2, 96], origin := 844 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[97, 35], origin := 272 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[67, 80, 56], origin := 256 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[85, 36], origin := 1000000039 }
      , { op := LGraphOp.Op_And, width := 2, deps := #[99, 100], origin := 264 }
      , { op := LGraphOp.Op_MuxBool, width := 2, deps := #[52, 56, 101], origin := 284 }
      , { op := LGraphOp.Op_Sext, width := 2, deps := #[82, 37], origin := 1000000041 }
      ]
    outputs  := #[
        { slot := 84, width := 2 }
      , { slot := 2, width := 2 }
      , { slot := 83, width := 2 }
      , { slot := 103, width := 2 }
      , { slot := 38, width := 2 }
      , { slot := 60, width := 2 }
      , { slot := 67, width := 2 }
      , { slot := 49, width := 2 }
      , { slot := 39, width := 2 }
      , { slot := 40, width := 2 }
      , { slot := 41, width := 2 }
      , { slot := 2, width := 2 }
      , { slot := 3, width := 2 }
      , { slot := 81, width := 2 }
      , { slot := 72, width := 2 }
      , { slot := 66, width := 2 }
      , { slot := 59, width := 2 }
      , { slot := 68, width := 2 }
      , { slot := 69, width := 2 }
      , { slot := 42, width := 2 }
      , { slot := 43, width := 2 }
      , { slot := 67, width := 2 }
      , { slot := 78, width := 2 }
      , { slot := 62, width := 2 }
      , { slot := 54, width := 2 }
      , { slot := 44, width := 2 }
      , { slot := 45, width := 2 }
      , { slot := 46, width := 2 }
      , { slot := 52, width := 1 }
      , { slot := 47, width := 2 }
      ]
    flops    := #[
        { width := 2, din := 93, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 95, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 2, din := 98, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 2, din := 102, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
