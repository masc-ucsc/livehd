-- Emitted by pass.lean in `formal.lean.mode=verified_compiler`.
-- The model comes from the verified compiler; the checks and theorems below
-- instantiate its generic correctness and all-fire compatibility results.
-- by `Compiler.compileDesign_correct`.  Slots are dense: sources occupy
-- 0..9 and node i occupies 10+i.
import LeanSemanticPrimitives.Compiler.CertIOCodec

set_option maxRecDepth 1000000
set_option maxHeartbeats 0

open Compiler

-- closed-term extraction is quadratic on a large array literal (cert_module.py)
set_option compiler.extract_closed false

def rstAS_designCert : DesignCert :=
  {
    sources  := #[
        SourceDesc.flopQ 0 3
      , SourceDesc.flopQ 1 3
      , SourceDesc.flopQ 2 1
      , SourceDesc.const 4 ((Int.ofNat 1))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 2 ((Int.ofNat 3))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.const 1 ((-Int.ofNat 1))
      , SourceDesc.const 1 ((Int.ofNat 1))
      , SourceDesc.input 1 1
      ]
    nodes    := #[
        { op := LGraphOp.Op_Sum 2, width := 4, deps := #[0, 3], origin := 128 }
      , { op := LGraphOp.Op_MuxBool, width := 4, deps := #[9, 10, 0], origin := 228 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[11, 4], origin := 84 }
      , { op := LGraphOp.Op_Xor, width := 3, deps := #[0, 1], origin := 48 }
      , { op := LGraphOp.Op_MuxBool, width := 3, deps := #[9, 13, 1], origin := 224 }
      , { op := LGraphOp.Op_Sext, width := 3, deps := #[14, 5], origin := 80 }
      , { op := LGraphOp.Op_Sext, width := 1, deps := #[2, 6], origin := 180 }
      , { op := LGraphOp.Op_MuxBool, width := 1, deps := #[9, 7, 16], origin := 76 }
      ]
    outputs  := #[
        { slot := 0, width := 3 }
      , { slot := 1, width := 3 }
      , { slot := 8, width := 1 }
      , { slot := 2, width := 1 }
      ]
    flops    := #[
        { width := 3, din := 12, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 3, din := 15, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      , { width := 1, din := 17, enable := none, resetPin := none, resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }
      ]
    memories := #[]
    clocks   := #[
        { name := "clk" }
      ]
  }
