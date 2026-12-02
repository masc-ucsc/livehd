# LIFT's RISC-V shared modules (prefix `LIFTRV`)

Today: `LIFTRV/Arch.lean`, the RV32 architectural state (pc, x0..x31 with x0 reading 0, the
machine-mode CSRs, the privilege mode) and its gate `LIFTRV/Audit.lean`. Next: what route 1 and
route 2 both use (decode fields, the commit record). See `../../README.md`.
