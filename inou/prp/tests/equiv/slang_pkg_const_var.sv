// Package-scope `const` VARIABLES (mascrtl scoore_fpu.v FP_ROUND_*,
// retry_common.v Reclock_*). slang does not fold them as elaboration
// constants, and the reader used to read every one as ? (a silent miscompile:
// LEC of the Verilog against Pyrope regenerated from it cannot see it). The
// Pyrope twin is an independent model, so this pair does.
package slang_pkg_const_var_pk;
  typedef logic [1:0] T;
  const T K = 2'b10;
  const logic [3:0] M = 4'hA;
  const logic [3:0] B = {K, 2'b01};  // reads another const: 4'b1001
  function automatic logic [3:0] mix(input logic [3:0] v);
    return v ^ M;
  endfunction
endpackage
module slang_pkg_const_var(input [1:0] sel, input [3:0] v, output y, output logic [1:0] r,
                           output logic [2:0] w, output [3:0] z, output [3:0] f, output [3:0] b,
                           output logic [1:0] u);
  import slang_pkg_const_var_pk::*;
  const logic [1:0] MK = 2'b01;  // a module-scope const in a casez item
  assign b = v ^ B;
  always_comb begin
    casez ({v[1], sel})
      {1'b?, MK}: u = 2'd1;
      default:    u = 2'd2;
    endcase
  end
  assign y = (sel == K);
  always_comb begin
    case (sel)
      K: r = 2'd3;
      2'b01: r = 2'd1;
      default: r = 2'd0;
    endcase
  end
  always_comb begin
    casez ({v[0], sel})
      {1'b?, K}: w = 3'd5;
      {1'b1, 2'b0?}: w = 3'd6;
      default: w = 3'd7;
    endcase
  end
  assign z = v ^ M;
  assign f = mix(v);
endmodule
