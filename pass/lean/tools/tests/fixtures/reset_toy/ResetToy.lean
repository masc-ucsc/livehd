import RstALit
import RstBLit
import RstCLit
import HDLProof.Check.ResetAll

/-! The reset toy (tests/reset_all_test.sh): `Check.resetAllB` and what it gives, on lhd's
certificates of rstA.sv (every flop resets asynchronously on rst_ni, input 2; one to a nonzero value)
and rstB.sv (flop d has no reset); `Check.resetFreeB` on rstC.sv (the counter c resets, the word m,
flop 1, has no reset). -/

open Compiler HDLProof.Check

/-- Every flop of rstA resets asynchronously, active low, on `rst_ni`: decided in the kernel. -/
theorem rstA_reset : resetAllB rstA_designCert 2 = true := by decide

/-- **A reset cycle of rstA**: with `rst_ni` 0, the next state is the reset state, whatever the
state, the other inputs and the edges. -/
theorem rstA_next (e : ClockEdges) {i : RuntimeInput} (hi : i[2]? = some (mk_bv 1 0)) (s : RuntimeState) :
    (interpretDesign rstA_designCert e i s).nextState = resetState rstA_designCert :=
  resetAll_next rstA_reset e hi s

-- negative controls: another input is not the reset; rstB has a flop without reset; rstA's k
-- resets to 5, so its reset state is not the all-zero state
#guard resetAllB rstA_designCert 1 == false
#guard resetAllB rstB_designCert 2 == false
#guard resetZeroB rstA_designCert == false
#guard (resetState rstA_designCert).flops.toList.map bv_uint == [0, 5, 0]

/-- Every flop of rstC but `m` (flop 1) resets asynchronously, active low, on `rst_ni`: decided. -/
theorem rstC_reset : resetFreeB rstC_designCert 2 [1] = true := by decide

/-- **A reset cycle of rstC**: with `rst_ni` 0, the next state is a start of the power-on state with
`m` free (`c` at its reset value, `m` whatever the cycle leaves in it), the start a verdict of
`sym_refmap refmap ... init:reset_free` covers. -/
theorem rstC_next (e : ClockEdges) {i : RuntimeInput} (hi : i[2]? = some (mk_bv 1 0)) {s : RuntimeState}
    (hw : FlopsW rstC_designCert s) :
    HDLProof.Sym.StartIn (Projection.HwMem.initStateOf rstC_designCert) [1]
      ⟨(interpretDesign rstC_designCert e i s).nextState.flops, #[]⟩ :=
  (reset_next_startIn rstC_reset e hi hw).1

-- negative controls: rstC is refused with every flop required to reset, with m not free, and on
-- another input
#guard resetAllB rstC_designCert 2 == false
#guard resetFreeB rstC_designCert 2 [] == false
#guard resetFreeB rstC_designCert 1 [1] == false

#print axioms rstA_next
#print axioms rstC_next
