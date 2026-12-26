// audit_controls_test: a register, a memory and an adder; exported in verified_compiler mode and in
// legacy mode with its bridge and the chunked well-formedness proof
module ram_reg_test(input clk, input we, input [1:0] wa, input [1:0] ra, input [7:0] wd,
                    output [7:0] rd, output [7:0] q);
  reg [7:0] mem [0:3];
  reg [7:0] r;
  always @(posedge clk) begin
    if (we) mem[wa] <= wd;
    r <= mem[ra] + 8'd1;
  end
  assign rd = r;
  assign q = 8'd171;
endmodule
