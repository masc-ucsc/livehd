/-
# Translation validation's step on the optimized program, proved

`reify_design_chunked D as F … opt` reifies the program vc runs: `compileDesign`'s, after the
proved optimizer (`ResidualOpt`); `prove_reified_chunked D as F … opt` proves the reified model
equal to `interpretDesign D` through the optimizer's checker (`validate_sound`) and
`compileDesign_correct`. This probe runs both on designs that exercise every pass and the state
rules:

* `fxOpt`: constants folded and shared, a repeated expression, a copy, a mux with a constant
  select, an unread node; a flop with an enable and a synchronous reset, one with an asynchronous
  reset; a memory written and read in the same step.
* `fxMemAll`: a memory on two clock domains with a commit table, an asynchronous whole-array
  reset, a byte-enable write, a whole-array load and a whole-array read.
* `zDesign`: no node at all (one empty chunk).

With `tables` the models keep memories as vc's tables (`Compiler/ReifyTab`), and the theorem is
`absRes (F e i st) = interpretDesign D e i (absS st)`: the table step, read through the tables, is
`interpretDesign`'s from the state the tables stand for. `tables` without `opt` reifies the
compiled program, its sources and roots read from the certificate, and the proof relates it to
`compileDesign` chunk by chunk, as the unoptimized proof does.

Each model is checked against `interpretDesign` on stimuli with every clock pattern (the theorem
is the claim; the runs show the models are the ones proved). Each `correct` is audited
(`prove_reified_chunked` refuses an axiom outside propext, Classical.choice, Quot.sound) and its
axioms printed.

Run: `lake env lean probes/d3/d3_tv_opt_test.lean` from formal/lean.
-/
import LeanSemanticPrimitives.Compiler.ReifyProof
import LeanSemanticPrimitives.Compiler.D3Harness

open Compiler

/-- inputs a8 0, b8 1, en 2, addr 3 (4 bits), d 4 (8 bits), rst 5; constants 5 (twice), 1, 0;
flops: acc (enable, synchronous reset, reset value 3), asy (asynchronous reset to 0x5A); a
16 x 8 memory. -/
def fxOpt : DesignCert :=
  { sources  := #[ SourceDesc.input 0 8, SourceDesc.input 1 8, SourceDesc.input 2 1
                 , SourceDesc.input 3 4, SourceDesc.input 4 8, SourceDesc.input 5 1
                 , SourceDesc.const 8 5, SourceDesc.const 8 5, SourceDesc.const 1 1
                 , SourceDesc.const 8 0, SourceDesc.flopQ 0 8, SourceDesc.flopQAsync 1 8 5 0x5A false
                 , SourceDesc.memImg 0 4 8 ]
    nodes    := #[ { op := LGraphOp.Op_And, width := 8, deps := #[0, 6], origin := 0 }           -- 13
                 , { op := LGraphOp.Op_And, width := 8, deps := #[0, 7], origin := 1 }           -- 14: 13 again
                 , { op := LGraphOp.Op_Or,  width := 8, deps := #[13], origin := 2 }             -- 15: a copy
                 , { op := LGraphOp.Op_Sum 2, width := 8, deps := #[6, 7], origin := 3 }         -- 16: folded
                 , { op := LGraphOp.Op_MuxBool, width := 8, deps := #[8, 0, 1], origin := 4 }    -- 17: known select
                 , { op := LGraphOp.Op_Xor, width := 8, deps := #[14, 15, 16], origin := 5 }
                 , { op := LGraphOp.Op_Not, width := 8, deps := #[1], origin := 6 }             -- unread
                 , { op := LGraphOp.Op_MemWrite, width := 8, deps := #[12, 3, 4, 2], origin := 7 } -- 20
                 , { op := LGraphOp.Op_MemRead, width := 8, deps := #[20, 3, 8], origin := 8 }
                 , { op := LGraphOp.Op_Sum 2, width := 8, deps := #[10, 17], origin := 9 }
                 , { op := LGraphOp.Op_Xor, width := 8, deps := #[11, 18], origin := 10 } ]
    outputs  := #[ { slot := 18, width := 8 }, { slot := 21, width := 8 }, { slot := 10, width := 8 }
                 , { slot := 11, width := 8 } ]
    flops    := #[ { width := 8, din := 22, enable := some 2, resetPin := some 5, resetValue := 3,
                     resetActiveLow := false }
                 , { width := 8, din := 23, enable := none, resetPin := some 5, resetValue := 0x5A,
                     resetActiveLow := false, asyncReset := true } ]
    memories := #[ { aw := 4, dw := 8, nextImg := 20 } ]
    clocks   := #[ { name := "clock" } ] }

/-- inputs addr 0 (2 bits), d 1 (8), en 2, be 3 (2), bus 4 (32), en2 5, rst 6, addr2 7 (2); a
4 x 8 memory on clock 0 (port A) and clock 1 (port B, byte enables of 4 bits) with a commit
table; a whole-array load after both ports, read back onto a bus and at an address; while rst is
high the memory is cleared (asynchronous whole-array reset). -/
def fxMemAll : DesignCert :=
  { sources  := #[ SourceDesc.input 0 2, SourceDesc.input 1 8, SourceDesc.input 2 1
                 , SourceDesc.input 3 2, SourceDesc.input 4 32, SourceDesc.input 5 1
                 , SourceDesc.input 6 1, SourceDesc.input 7 2, SourceDesc.memImg 0 2 8
                 , SourceDesc.const 32 0 ]
    nodes    := #[ { op := LGraphOp.Op_MemWrite, width := 8, deps := #[8, 0, 1, 2], origin := 0 }      -- 10: A
                 , { op := LGraphOp.Op_MemWriteBE 4, width := 8, deps := #[8, 7, 1, 3], origin := 1 }  -- 11: B
                 , { op := LGraphOp.Op_MemWriteBE 4, width := 8, deps := #[10, 7, 1, 3], origin := 2 } -- 12: A, B
                 , { op := LGraphOp.Op_MemLoad 4, width := 8, deps := #[12, 4, 5], origin := 3 }       -- 13
                 , { op := LGraphOp.Op_MemToBus 4, width := 32, deps := #[13], origin := 4 }
                 , { op := LGraphOp.Op_MemRead, width := 8, deps := #[13, 0, 2], origin := 5 }
                 , { op := LGraphOp.Op_MemLoad 4, width := 8, deps := #[8, 9, 6], origin := 6 } ]     -- 16
    outputs  := #[ { slot := 14, width := 32 }, { slot := 15, width := 8 } ]
    flops    := #[]
    memories := #[ { aw := 2, dw := 8, nextImg := 13, clock := 0,
                     commits := #[{ mask := 1, nextImg := 10 }, { mask := 2, nextImg := 11 }],
                     asyncImg := some 16 } ]
    clocks   := #[ { name := "clk_a" }, { name := "clk_b" } ] }

/-- No node: outputs and the flop read sources only. -/
def zDesign : DesignCert :=
  { sources  := #[ SourceDesc.input 0 4, SourceDesc.flopQ 0 4 ]
    nodes    := #[]
    outputs  := #[ { slot := 0, width := 4 }, { slot := 1, width := 4 } ]
    flops    := #[ { width := 4, din := 0, enable := none, resetPin := none
                   , resetValue := 0, resetActiveLow := false, clock := 0
                   , asyncReset := false } ]
    memories := #[]
    clocks   := #[ { name := "clock" } ] }

reify_design_chunked fxOpt as kOpt size 2 opt
prove_reified_chunked fxOpt as kOpt size 2 opt
reify_design_chunked fxMemAll as kMem size 2 opt
prove_reified_chunked fxMemAll as kMem size 2 opt
reify_design_chunked zDesign as kZ size 32 opt
prove_reified_chunked zDesign as kZ size 32 opt

reify_design_chunked fxOpt as tOpt size 2 opt tables
prove_reified_chunked fxOpt as tOpt size 2 opt tables
reify_design_chunked fxMemAll as tMem size 2 opt tables
prove_reified_chunked fxMemAll as tMem size 2 opt tables
reify_design_chunked zDesign as tZ size 32 opt tables
prove_reified_chunked zDesign as tZ size 32 opt tables
reify_design_chunked fxMemAll as tMemC size 3 tables
prove_reified_chunked fxMemAll as tMemC size 3 tables
reify_design_chunked fxOpt as tPlain size 2 tables
prove_reified_chunked fxOpt as tPlain size 2 tables
reify_design_chunked zDesign as tZC size 32 tables
prove_reified_chunked zDesign as tZC size 32 tables

/-- info: 'kOpt.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms kOpt.correct
/-- info: 'kMem.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms kMem.correct
/-- info: 'kZ.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms kZ.correct

/-- info: 'tOpt.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms tOpt.correct
/-- info: 'tMem.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms tMem.correct
/-- info: 'tZ.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms tZ.correct
/-- info: 'tMemC.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms tMemC.correct
/-- info: 'tPlain.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms tPlain.correct
/-- info: 'tZC.correct' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in
#print axioms tZC.correct

-- the optimizer changed the programs (else this probe would test nothing it did not before)
#guard kOpt.srcs.size < fxOpt.sources.size
#guard kOpt.Ropt.bindings.size < fxOpt.nodes.size

open Compiler.D3 in
/-- The model and `interpretDesign` agree on stimulus `k` under every pattern of `n` clocks. -/
def agreesAll (D : DesignCert) (F : ClockEdges → RuntimeInput → RuntimeState → RuntimeResult)
    (k : Nat) : Bool :=
  (List.range (2 ^ D.clocks.size)).all fun p =>
    let e : ClockEdges := Array.ofFn (n := D.clocks.size) fun j => p.testBit j.val
    sameResult (F e (stimIn D k) (stimSt D k)) (interpretDesign D e (stimIn D k) (stimSt D k))
      (addrPlan D)

#guard (List.range 24).all (agreesAll fxOpt kOpt)
#guard (List.range 24).all (agreesAll fxMemAll kMem)
#guard (List.range 8).all (agreesAll zDesign kZ)

open Compiler.D3 in
/-- As `agreesAll`, for a model on tables: started from the tables of the stimulus state (over
each memory's `2 ^ aw` words), read back through them. -/
def agreesAllTab (D : DesignCert)
    (F : ClockEdges → RuntimeInput → ResidualFlat.RuntimeStateF → Array BV × ResidualFlat.RuntimeStateF)
    (k : Nat) : Bool :=
  (List.range (2 ^ D.clocks.size)).all fun p =>
    let e : ClockEdges := Array.ofFn (n := D.clocks.size) fun j => p.testBit j.val
    let s := ResidualFlat.ofState (fun m => (D.memories[m]?.map (2 ^ ·.aw)).getD 0) (stimSt D k)
    sameResult (ResidualFlat.absRes (F e (stimIn D k) s))
      (interpretDesign D e (stimIn D k) (stimSt D k)) (addrPlan D)

#guard (List.range 24).all (agreesAllTab fxOpt tOpt)
#guard (List.range 24).all (agreesAllTab fxMemAll tMem)
#guard (List.range 24).all (agreesAllTab fxMemAll tMemC)
#guard (List.range 24).all (agreesAllTab fxOpt tPlain)
#guard (List.range 8).all (agreesAllTab zDesign tZC)
#guard (List.range 8).all (agreesAllTab zDesign tZ)
