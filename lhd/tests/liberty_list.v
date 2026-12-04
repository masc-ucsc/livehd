// Fixture of lhd_liberty_list_test.sh: registered logic that needs the combinational and the flop view.
module liberty_list(input clk, input [3:0] a, input [3:0] b, output reg [3:0] y);
  reg [3:0] s;
  always @(posedge clk) begin
    s <= a ^ b;
    y <= (s ^ {b[0], a[3:1]}) & ~{a[0], s[3:1]};
  end
endmodule
