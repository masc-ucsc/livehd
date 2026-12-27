// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
module top(input clk, en, a, b, load, rst, input [63:0] d,
           output [8:0] foo, also, output [2:0] named,
           output reg [7:0] shared_q, mixed, masked, nested, cleared,
           output reg [15:8] split, output reg [6:8] reverse_q);
  reg [7:0] bar;
  reg [8:6] myreg;
  assign named = myreg;
  assign foo = {1'b0, bar};
  assign also = en ? {1'b0, d[15:8]} : {1'b0, shared_q};

  always_ff @(posedge clk) begin
    bar <= en ? d[7:0] : foo;
    shared_q <= also;
    if (en) myreg <= d[18:16];
    if (en) reverse_q <= d[21:19];

    // Reading a different bit of the same word is a write, even on the false arm.
    mixed[0] <= b ? d[22] : mixed[1];
    mixed[7:1] <= a ? d[29:23] : mixed[7:1];
    if (a) split[15:12] <= d[33:30];
    if (b) split[11:8] <= d[37:34];
    masked <= (masked & {8{~a}}) | (d[45:38] & {8{a}});

    if (load) begin
      nested[7:4] <= a ? d[49:46] : nested[7:4];
      nested[3:0] <= d[53:50];
    end
    if (rst) cleared <= 8'h91;
    else begin
      if (a) cleared[7:4] <= d[57:54];
      if (b) cleared[3:0] <= d[61:58];
    end
  end
endmodule
