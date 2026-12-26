module reg_partial_after_branch(
  input            clock,
  input      [1:0] a,
  input      [1:0] b,
  input            c,
  input            e,
  output reg [1:0] y
);
  // The last write keeps what the branch wrote to the other bit.
  always @(posedge clock) begin
    y <= a & b;
    if (e) y[0] <= c;
    y[1] <= a[0];
  end
endmodule
