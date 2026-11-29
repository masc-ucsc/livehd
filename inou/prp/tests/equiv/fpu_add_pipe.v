// The stage chain of mascrtl code/fpu/rtl/fp_add64.v (three `stage` retry
// flops, payload narrowed), each stage as fflop.v.
module fpu_add_pipe(input clock, input reset,
                    input  [15:0] a, input a_valid, output a_retry,
                    output [9:0]  r, output r_valid, input r_retry);
  wire [15:0] p1; wire p1_valid, p1_retry;
  wire [8:0]  p2; wire p2_valid, p2_retry;
  fflop #(.Size(16)) p1_s (.clk(clock), .reset(reset), .clear(1'b0),
    .din(a), .dinValid(a_valid), .dinRetry(a_retry),
    .q(p1),  .qValid(p1_valid),  .qRetry(p1_retry));
  fflop #(.Size(9)) p2_s (.clk(clock), .reset(reset), .clear(1'b0),
    .din({1'b0, p1[7:0]} + {1'b0, p1[15:8]}), .dinValid(p1_valid), .dinRetry(p1_retry),
    .q(p2),  .qValid(p2_valid),  .qRetry(p2_retry));
  fflop #(.Size(10)) p3_s (.clk(clock), .reset(reset), .clear(1'b0),
    .din({1'b0, p2} + 10'd1), .dinValid(p2_valid), .dinRetry(p2_retry),
    .q(r),   .qValid(r_valid),   .qRetry(r_retry));
endmodule

// fflop: the fluid flop, ../fluid/examples/rtl/fflop.v (USE_SELF_W2R1, the
// Flop based W2R1 variation), copied verbatim minus the license banner and the
// latch-based alternative, plus the two payload enables of subtask H (marked
// below): a payload register loads only when it holds a token next cycle.
module fflop
  #(parameter Size=1)
    (input                     clk
     ,input                    reset
     ,input                    clear

     ,input  logic [Size-1:0]  din
     ,input  logic             dinValid
     ,output logic             dinRetry

     ,output logic [Size-1:0]  q
     ,input  logic             qRetry
     ,output logic             qValid
     );

  logic [Size-1:0] shadowq;
  logic c1;
  logic c2;
  logic shadowValid;

  logic          priv_qValid;
  always_comb begin
    qValid = priv_qValid;
  end

  logic          priv_dinRetry;
  always_comb begin
    dinRetry = priv_dinRetry;
  end

  // Inputs private signals
  logic          priv_qRetry;
  always_comb begin
    priv_qRetry = qRetry;
  end
  logic          priv_dinValid;
  always_comb begin
    priv_dinValid = dinValid;
  end

  always_comb begin
    c1 = (priv_qValid & priv_qRetry); // resend (even with failure, we can have a resend)
    c2 = priv_dinValid | shadowValid; // pending
  end

  always @(posedge clk) begin
    if (reset || clear) begin
      shadowValid <= 'b0;
    end else begin
      shadowValid <= (c1 & c2);
    end
  end

  logic s_enable;
  always_comb begin
    s_enable = !shadowValid;
  end

  // LiveHD subtask H (payload enables): the shadow loads only a token the
  // retry turns back (c1 and c2 while it is empty); fflop.v loads it whenever
  // it is empty. Its valid is unchanged, so only don't-care payload differs.
  always@ (posedge clk) begin
    if (s_enable & c1 & c2) begin
      shadowq <= din;
    end
  end

  always @(posedge clk) begin
    if (c1) begin
      q <= q;
    end else if (!c2) begin
      q <= q;  // LiveHD subtask H: no token pending, the payload holds
    end else if (s_enable) begin
      q <= din;
    end else begin
      q <= shadowq;
    end
  end

  logic priv_qValidla2;
  always @(posedge clk) begin
    if (reset || clear) begin
      priv_qValidla2 <='b0;
    end else begin
      priv_qValidla2 <= (c1 | c2);
    end
  end

  always_comb begin
    priv_qValid = priv_qValidla2;
  end

  always_comb begin
   priv_dinRetry = shadowValid | reset;
  end
endmodule
