/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V: RV32's widths for `ISem`

`ISem` (`pass/ISA/Shared/LIFT/ISem.lean`) is parametric in an ISA's widths. Both RISC-V routes use
these: 32-bit registers, pc and addresses, 5-bit register numbers, 12-bit CSR numbers. It is an
`abbrev`, so that `isemSig.xlen` is `32` wherever Lean compares types.
-/
import LIFT.ISem

namespace LIFTRV

/-- RV32's widths for `ISem`. -/
abbrev isemSig : LIFT.ISem.Sig := { xlen := 32, rw := 5, cw := 12 }

end LIFTRV
