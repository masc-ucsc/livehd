import RstALit
import RstBLit
import HDLProof.Check.ResetAll

/-! The reset toy (tests/reset_all_test.sh): `Check.resetAllB` and what it gives, on lhd's
certificates of rstA.sv (every flop resets asynchronously on rst_ni, input 2; one to a nonzero value)
and rstB.sv (flop d has no reset). -/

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

#print axioms rstA_next
