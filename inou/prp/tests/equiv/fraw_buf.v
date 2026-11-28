// The circuit of fraw_buf.prp: the raw fluid body as written, with the
// minted handshake ports of its fluid interface.
module fraw_buf(input clock, input reset,
                input  [7:0] a, input  a_valid, output a_retry,
                output [7:0] r, output r_valid, input  r_retry);
  reg       full;
  reg [7:0] data;
  always @(posedge clock) begin
    if (reset) begin
      full <= 1'b0;
      data <= 8'd0;
    end else if (!full) begin
      if (a_valid) begin
        data <= a;
        full <= 1'b1;
      end
    end else if (!r_retry) begin
      full <= 1'b0;
    end
  end
  assign a_retry = full;
  assign r       = data;
  assign r_valid = full;
endmodule
