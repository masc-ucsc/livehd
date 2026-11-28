module empty_reg_enable(input clock, input rst_n, input en, input push, input [7:0] d,
                        output full, output [7:0] q, output g, output [7:0] gq, output u);
  reg       s_valid, t_vld, t_valid;
  reg [7:0] s, t;
  always @(posedge clock) begin
    if (!rst_n) begin
      s_valid <= 1'b0;
      t_vld   <= 1'b0;
      t_valid <= 1'b0;
    end else begin
      if (en && push) s_valid <= 1'b1;
      if (push) t_vld <= 1'b1;
      if (push) t_valid <= 1'b1;
    end
    if (en && push) s <= d;
    if (push) t <= d;
  end
  assign full = s_valid;
  assign q    = s;
  assign g    = t_vld;
  assign gq   = t;
  assign u    = t_valid;
endmodule
