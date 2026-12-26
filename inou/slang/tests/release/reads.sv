// Reads that can see whether a bit is released: === and !==, and the selector of case, casez, casex and case inside.
// `~a` keeps the top inputs out of the tests: an operator always drives its result.
// :not_icarus: inside_selector

module case_equality(input [1:0] a, e, output [5:0] y);
  wire [1:0] n;
  assign n[0] = e[0] ? ~a[0] : 1'bz;
  assign n[1] = e[1] ? ~a[1] : 1'bz;
  assign y[0] = n === 2'bzz;
  assign y[1] = n !== 2'b1z;
  assign y[2] = n === 2'b01;
  assign y[3] = n !== 2'b10;
  assign y[4] = n[1] === 1'bz && n[0] !== 1'bz;
  assign y[5] = n === 2'bx1;
endmodule

module case_equality_nets(input [1:0] a, b, ea, eb, output y, z);
  wire [1:0] n, m;
  genvar i;
  generate for (i = 0; i < 2; i = i + 1) begin
    assign n[i] = ea[i] ? ~a[i] : 1'bz;
    assign m[i] = eb[i] ? ~b[i] : 1'bz;
  end endgenerate
  assign y = n === m;
  assign z = n !== {m[0], 1'b1};
endmodule

// The top input itself is compared, so it gets a companion input.
module tested_input(input [1:0] a, input e, output y, z);
  wire n = e ? a[0] : 1'bz;
  assign y = n === 1'bz;
  assign z = a[1] !== 1'bz;
endmodule

module tested_bus(input a, b, ea, eb, output y, idle, busy);
  wire n;
  assign n = ea ? ~a : 1'bz;
  assign n = eb ? ~b : 1'bz;
  assign y = n;
  assign idle = n === 1'bz;
  assign busy = n !== 1'bz;
endmodule

// The output is read back and compared.
module tested_output(input [1:0] a, e, output [1:0] y, output z);
  assign y[0] = e[0] ? ~a[0] : 1'bz;
  assign y[1] = e[1] ? ~a[1] : 1'bz;
  assign z = y === 2'bzz || (y[0] === 1'bz && e[1]);
endmodule

module case_selector(input [2:0] a, e, output reg [1:0] y);
  wire [2:0] s;
  genvar i;
  generate for (i = 0; i < 3; i = i + 1) assign s[i] = e[i] ? ~a[i] : 1'bz;
  endgenerate
  always @*
    case (s)
      3'b1z0: y = 0;
      3'bzzz: y = 1;
      3'b001: y = 2;
      default: y = 3;
    endcase
endmodule

module casez_selector(input [2:0] a, e, output reg [1:0] y);
  wire [2:0] s;
  genvar i;
  generate for (i = 0; i < 3; i = i + 1) assign s[i] = e[i] ? ~a[i] : 1'bz;
  endgenerate
  always @*
    casez (s)
      3'b1??: y = 0;
      3'b01?: y = 1;
      3'b001: y = 2;
      default: y = 3;
    endcase
endmodule

module casex_selector(input [1:0] a, e, output reg [1:0] y);
  wire [1:0] s;
  assign s[0] = e[0] ? ~a[0] : 1'bz;
  assign s[1] = e[1] ? ~a[1] : 1'bz;
  always @*
    casex (s)
      2'b0x: y = 1;
      2'b1?: y = 2;
      default: y = 0;
    endcase
endmodule

module casez_bus(input a, b, ea, eb, output reg [1:0] y, input c);
  wire n;
  assign n = ea ? ~a : 1'bz;
  assign n = eb ? ~b : 1'bz;
  always @*
    casez ({n, c})
      2'b?1: y = 1;
      2'b1?: y = 2;
      default: y = 3;
    endcase
endmodule

// The released bit is only under a wildcard digit.
module inside_selector(input [1:0] a, input e, output logic [1:0] y, output z);
  wire [1:0] s;
  assign s[0] = e ? ~a[0] : 1'bz;
  assign s[1] = ~a[1];
  always_comb
    case (s) inside
      2'b1?: y = 1;
      default: y = 2;
    endcase
  assign z = s ==? 2'b1?;
endmodule

// The data of a tested bus is also ordinary data: a pin of the top is two-state for everything but the test.
module tri_cell(input a, e, output q);
  assign q = e ? a : 1'bz;
endmodule
module data_of_tested_bus(input a, b, ea, eb, output y, idle, z);
  wire n;
  assign n = ea ? a : 1'bz;
  assign n = eb ? b : 1'bz;
  assign idle = n === 1'bz;
  assign y = n;
  tri_cell u(a, ea, z);
endmodule
