// The circuit LiveHD generates for fbuf_noretry.prp: the fluid stage is one
// fflop.v (its shadow valid never sets, since nothing retries it).
module fbuf_noretry(input clock, input reset,
                    input  [7:0]  a, input  a_valid, output a_retry,
                    output [15:0] s, output s_valid, input  s_retry);
  wire [7:0] t_q;
  wire       t_valid;
  wire       t_dinretry;
  reg [15:0] total;
  // Stage 0 reads a and writes t and s; it commits when the flop takes the
  // token (fflop.v: dinRetry = shadowValid or reset) and s is not retried.
  assign s       = total;
  assign s_valid = a_valid & !t_dinretry;
  assign a_retry = s_retry | t_dinretry;
  fflop #(.Size(8)) t (.clk(clock), .reset(reset), .clear(1'b0),
    .din(a), .dinValid(a_valid & !s_retry), .dinRetry(t_dinretry),
    .q(t_q), .qValid(t_valid), .qRetry(1'b0));
  always @(posedge clock) begin
    if (reset) begin
      total <= 16'd0;
    end else if (t_valid) begin
      total <= total + t_q;               // stage 1 commits whenever t is there
    end
  end
endmodule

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

  always@ (posedge clk) begin
    if (s_enable) begin
      shadowq <= din;
    end
  end

  always @(posedge clk) begin
    if (c1) begin
      q <= q;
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
