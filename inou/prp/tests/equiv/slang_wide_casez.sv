// A casez wider than 64 bits (reduced from mascrtl fp_sqrt64.v:339, the
// {exp, man, sign} special-value decode with 1'b? / 64'b? items). The reader
// rejected it ("wildcard case items wider than 64 bits"); it now builds the
// masked compare with wide literals.
module slang_wide_casez(input [10:0] e, input [63:0] m, input s, output logic [1:0] y);
  always_comb begin
    casez ({e, m, s})
      {11'h000, 64'b0, 1'b?}:                y = 2'd0; // zero, either sign
      {11'h7FF, 64'h8000000000000000, 1'b0}: y = 2'd1; // +inf
      {11'h7FF, 64'b?, 1'b?}:                y = 2'd2; // nan / -inf
      default:                               y = 2'd3;
    endcase
  end
endmodule
