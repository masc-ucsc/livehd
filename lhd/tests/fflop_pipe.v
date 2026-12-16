// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Two fluid flops (tech/rtl/fluid/fflop.v) in a pipeline: the Verilog twin of
// fflop_pipe.prp (a fluid body with fflop=true). Instance names t1/t2 are the
// Pyrope stage names, so the Fflop cells of both pair by name.
module fflop_pipe(input clock, input reset,
                  input [7:0] a, input a_valid, output a_retry,
                  output [7:0] r, output r_valid, input r_retry);
  wire [7:0] t1;
  wire       t1_valid;
  wire       t1_retry;
  fflop #(.Size(8)) t1_s(.clk(clock), .reset(reset), .clear(1'b0),
                         .din(a + 8'd1), .dinValid(a_valid), .dinRetry(a_retry),
                         .q(t1), .qRetry(t1_retry), .qValid(t1_valid));
  fflop #(.Size(8)) t2_s(.clk(clock), .reset(reset), .clear(1'b0),
                         .din(t1), .dinValid(t1_valid), .dinRetry(t1_retry),
                         .q(r), .qRetry(r_retry), .qValid(r_valid));
endmodule
