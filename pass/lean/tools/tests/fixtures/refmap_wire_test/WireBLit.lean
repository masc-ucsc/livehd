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

def wireB_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 1
      , SourceDesc.flopQ 1 3
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 ((-Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 (0)
      , SourceDesc.const 1 (0)
      , SourceDesc.const 2 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 2))
      , SourceDesc.input 3 1
      , SourceDesc.input 2 3
      , SourceDesc.input 4 1
      ]
    nodes    := #[
        { op := LGraphOp.Op_EQ, width := 1, deps := #[0, 2], origin := 136 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[0, 3], origin := 168 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[13, 0], origin := 36 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[16, 15, 4], origin := 60 }
      , { op := LGraphOp.Op_And, width := 1, deps := #[11, 14], origin := 32 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[18, 17, 5], origin := 80 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[18, 1, 12], origin := 228 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[20, 6], origin := 64 }
      ]
    outputs  := #[
        { slot := 14, width := 1 }
      , { slot := 7, width := 1 }
      , { slot := 1, width := 3 }
      , { slot := 0, width := 1 }
      , { slot := 8, width := 1 }
      , { slot := 9, width := 2 }
      , { slot := 10, width := 2 }
      ]
    flops    := #[
        { width := 1, din := 19, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 21, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
