// The circuit of fraw_fire.prp: a.[fire] = a_valid && !a_retry and
// r.[fire] = r_valid && !r_retry, from the handshake the body drives.
module fraw_fire(input clock, input reset,
                 input  [7:0] a, input  a_valid, output a_retry,
                 output [7:0] r, output r_valid, input  r_retry);
  reg       full;
  reg [7:0] data;
  wire a_fire = a_valid && !a_retry;
  wire r_fire = full && !r_retry;
  always @(posedge clock) begin
    if (reset) begin
      full <= 1'b0;
      data <= 8'd0;
    end else begin
      if (r_fire) full <= 1'b0;
      if (a_fire) begin
        data <= a;
        full <= 1'b1;
      end
    end
  end
  assign a_retry = full && r_retry;
  assign r       = data;
  assign r_valid = full;
endmodule
