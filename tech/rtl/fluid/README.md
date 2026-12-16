# tech/rtl/fluid — fluid (valid/retry) flop RTL

Reference Verilog for LiveHD's fluid flop, the `Fflop` LGraph cell
(`graph/cell.hpp`).

* `fflop.v` (from the fluid repository, `examples/rtl/fflop.v`,
  `USE_SELF_W2R1`): **the definition of the `Fflop` cell**. Two entries,
  `q` and `shadowq`, a posedge valid `qValid` and shadow valid
  `shadowValid` (reset and clear empty both), `dinRetry = shadowValid |
  reset`. A Pyrope `fluid stage` is this flop, and the Verilog module
  `fflop` is read as one `Fflop` cell.
* `stage.v`, `stage_flop_retry.v`, `stage_latch_retry.v`,
  `register.v`, `retry_common.v` (from mascrtl `code/retry/rtl`,
  verbatim): the retry-stage library the MASC designs (the SCOORE FPU) were
  written with. `stage_flop_retry` (negedge `q`) and `stage_latch_retry`
  are latch/negedge implementations of the same fluid flop (owner ruling
  2026-11-30: latch based and flop based are both legal implementations of the
  one `fflop` behaviour). They match `fflop.v` when the inputs change after
  the posedge and stay stable through the negedge (the timing the library
  assumes); a design whose `qRetry` depends on a negedge-updated payload does
  not meet it, so LiveHD only treats the module named `fflop` as the cell.

All files keep their original BSD-3-Clause headers.
