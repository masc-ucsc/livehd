// Forms around a released bit that the reader once got wrong, and a few without z that the same checks found.

module reset_from_net(input clk, rst, e, input [1:0] a, output reg [1:0] q);
  wire [1:0] n;
  assign (weak0, weak1) n = 2'd1;
  assign n = e ? a : 2'bz;
  always @(posedge clk)
    if (rst) q <= n;
    else q <= ~a;
endmodule

module early_return(input [1:0] a, input e, f, output [1:0] y, z);
  function automatic [1:0] known(input [1:0] v, input en, other);
    if (en) return v;
    if (other) return ~v;
    return 2'b01;
  endfunction
  function automatic logic [1:0] releases(input [1:0] v, input en);
    if (en) return v;
    return 2'bz;
  endfunction
  assign y = known(a, e, f);
  assign z = releases(a, e);
endmodule

// `x` of a casez item matches a released bit alone, and a z selector matches a released item.
module case_digits(input [1:0] a, input e, output reg [1:0] w, x, y, z);
  wire [1:0] v = ~a;
  wire [1:0] n = e ? v : 2'bz;
  wire m = e ? v[0] : 1'bz;
  always @* casez (n) 2'b1x: w = 1; default: w = 0; endcase
  always @* case (2'b1z) n: x = 1; {v[1], n[0]}: x = 2; default: x = 3; endcase
  always @* case (m) 1'bz: y = 1; 1'bz: y = 2; default: y = 0; endcase
  always @* casez (v[1]) m: z = 1; default: z = 2; endcase
endmodule

module case_on_test(input d, en, output reg y);
  wire n;
  assign n = en ? ~d : 1'bz;
  always @* casez (1'b1) (n === 1'bz): y = 1; default: y = 0; endcase
endmodule

// An unsigned expression extends a signed operand with zeros, and so its drive with ones.
module mixed_sign(input signed [1:0] a, input [3:0] b, input e, s, output [3:0] y);
  assign y = s ? $signed(e ? a : 2'bz) : b;
endmodule

module signed_digits(input a, output signed [2:0] y, output [4:0] z);
  wire signed [2:0] n = 3'b1x0;
  assign y = 3'b01z;
  assign z = n;
endmodule

module signed_gate(input a, b, output y);
  wire signed n;
  nor u(n, a, b);
  assign y = n;
endmodule

module undriven_wildcard(input [1:0] a, input b, output reg y);
  wire n;
  always @* casez (n) a[0]: y = a[1]; default: y = b; endcase
endmodule

// The condition runs once, although the value and the drive both depend on it.
module side_effects(input [1:0] a, input d, output logic q, output logic [1:0] c);
  function automatic logic f(input logic x);
    c = c + 2'd1;
    return c[0] ^ x;
  endfunction
  always_comb begin
    c = a;
    q = f(1'b0) ? d : 1'bz;
  end
endmodule

// The complement drives, also in the two steps in which lhd prints it.
module two_step_complement(input [1:0] a, output t, output reg [1:0] q);
  assign t = a === 2'bzz;
  always @* begin
    q = a;
    q = ~q;
  end
endmodule
