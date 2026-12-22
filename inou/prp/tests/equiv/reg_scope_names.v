module reg_scope_names(input clock, input reset, input [7:0] d, input en, input sel,
  output [7:0] o, output [7:0] p, output [7:0] sum, output [7:0] q, output [7:0] n);
  reg [7:0] x, done, i;
  assign o   = en ? x : 8'd0;
  assign p   = sel ? d + 8'd1 : 8'd1;
  assign sum = d + (d ^ 8'd1) + (d ^ 8'd2);
  assign q   = en ? done : 8'd0;
  assign n   = sel ? i : 8'd0;
  always @(posedge clock) begin
    if (reset) begin
      x <= 8'd0; done <= 8'd3; i <= 8'd5;
    end else begin
      if (en)  begin x <= d; done <= d; end
      if (sel) i <= d;
    end
  end
endmodule
