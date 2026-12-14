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

def wireBS_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 1
      , SourceDesc.flopQ 1 1
      , SourceDesc.flopQ 2 3
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.input 3 1
      , SourceDesc.input 2 3
      , SourceDesc.input 1 1
      ]
    nodes    := #[
        { op := LGraphOp.Op_EQ, width := 1, deps := #[3, 0], origin := 132 }
      , { op := LGraphOp.Op_EQ, width := 1, deps := #[8, 4], origin := 116 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[12, 5], origin := 72 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[8, 10, 1], origin := 208 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[14, 6], origin := 76 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[8, 9, 2], origin := 212 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[16, 7], origin := 80 }
      ]
    outputs  := #[
        { slot := 11, width := 1 }
      , { slot := 0, width := 1 }
      , { slot := 1, width := 1 }
      , { slot := 2, width := 3 }
      ]
    flops    := #[
        { width := 1, din := 13, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 15, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 17, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
