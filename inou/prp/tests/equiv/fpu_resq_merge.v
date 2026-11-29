// The handshake of mascrtl code/fpu/rtl/fp_result_queue.v (payload narrowed to
// 8 bits, four sources), with its `stage` (the 2-entry retry flop) as fflop.v.
// Hand-written:   res_retry_add  = res_retry
//                 res_retry_mult = res_retry | (add_ready & mult_ready)
//                 res_retry_sqrt = res_retry | ((add_ready | mult_ready) & sqrt_ready)
//                 res_retry_div  = res_retry | ((add_ready | mult_ready | sqrt_ready) & div_ready)
// Pyrope (decision Q9, owner ruling R-A): the own valid is left out of each
// retry (the two agree whenever the input is valid), as below.
module fpu_resq_merge(input clock, input reset,
                      input  [7:0] add,  input add_valid,  output add_retry,
                      input  [7:0] mult, input mult_valid, output mult_retry,
                      input  [7:0] sqrt, input sqrt_valid, output sqrt_retry,
                      input  [7:0] div,  input div_valid,  output div_retry,
                      output [7:0] ex,   output ex_valid,  input ex_retry);
  wire       res_retry;
  wire       ex_start_next = add_valid | mult_valid | sqrt_valid | div_valid;
  wire [7:0] ex_next = add_valid ? add : mult_valid ? mult : sqrt_valid ? sqrt : div;
  assign add_retry  = res_retry;
  assign mult_retry = res_retry | add_valid;
  assign sqrt_retry = res_retry | add_valid | mult_valid;
  assign div_retry  = res_retry | add_valid | mult_valid | sqrt_valid;
  fflop #(.Size(8)) q (.clk(clock), .reset(reset), .clear(1'b0),
    .din(ex_next), .dinValid(ex_start_next), .dinRetry(res_retry),
    .q(ex),        .qValid(ex_valid),        .qRetry(ex_retry));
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
