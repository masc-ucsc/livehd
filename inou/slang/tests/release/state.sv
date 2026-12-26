// Registers and latches that hold a released bit: the register of the value gets a second one for its drive.

module reg_plain(input clk, input [3:0] a, input e, output reg [3:0] y);
  always @(posedge clk) y <= e ? a : 4'bz;
endmodule

module reg_reset(input clk, input rst, input [3:0] a, input e, output reg [3:0] y);
  always @(posedge clk)
    if (rst) y <= 4'bzz01;
    else if (e) y <= a;
    else y <= 4'b1zz0;
endmodule

module reg_async(input clk, input rst, input [3:0] a, input e, output reg [3:0] y);
  always @(posedge clk or posedge rst)
    if (rst) y <= 4'b0z1z;
    else y <= e ? a : 4'bz;
endmodule

// Without an else arm a register keeps its value and its drive.
module reg_enable(input clk, input rst, input [3:0] a, input e, z, output reg [3:0] y);
  always @(posedge clk)
    if (rst) y <= 4'd6;
    else if (z) y <= 'z;
    else if (e) y[2:0] <= a[2:0];
endmodule

module reg_initial(input clk, input [3:0] a, input e, output reg [3:0] y);
  initial y = 4'h5;
  always @(posedge clk)
    if (e) y <= a;
    else y <= 'z;
endmodule

module reg_partial(input clk, input [3:0] a, input e, output reg [3:0] y);
  always @(posedge clk) y[1:0] <= e ? a[1:0] : 2'bz;
  always @(posedge clk) y[3:2] <= a[3:2];
endmodule

module reg_blocking(input clk, input [3:0] a, input e, output reg [3:0] y);
  reg [3:0] t;
  always @(posedge clk) begin
    t = 4'bz;
    if (e) t[2:0] = a[2:0];
    y <= t;
  end
endmodule

// Two registers on one net.
module reg_bus(input clk, input [3:0] a, b, input e, f, output [3:0] y);
  reg [3:0] r, q;
  always @(posedge clk) r <= e ? a : 4'bz;
  always @(posedge clk) q <= f ? b : 4'bz;
  assign y = r;
  assign y = q;
endmodule

// A registered enable releases the net, not the register.
module reg_enabled_bus(input clk, input [3:0] a, b, input e, output [3:0] y);
  reg en;
  reg [3:0] ra;
  always @(posedge clk) begin
    en <= e;
    ra <= a;
  end
  assign y = en ? ra : 4'bz;
  assign y = en ? 4'bz : b;
endmodule

module latch_plain(input g, input [3:0] a, input e, output reg [3:0] y);
  always @*
    if (g) y = e ? a : 4'bz;
endmodule

module latch_internal(input g, input [3:0] a, b, input e, output [3:0] y);
  reg [3:0] r;
  always @*
    if (g) r = e ? a : 4'bz;
  assign y = r;
  assign y = e ? 4'bz : b;
endmodule

// A z as the default of a state register, which only a case with known items reads: no second register.
module fsm_default(input clk, input rst, input a, output reg y);
  reg [1:0] state, next;
  always @* begin
    next = 2'bz;
    y = 0;
    case (state)
      2'd0: next = a ? 2'd1 : 2'd0;
      2'd1: begin next = 2'd2; y = 1; end
      2'd2: next = 2'd0;
    endcase
  end
  always @(posedge clk)
    if (rst) state <= 0;
    else state <= next;
endmodule

// A register behind the port of a child stores the released bit as unknown.
module reg_stage(input clk, input [3:0] d, output reg [3:0] q);
  always @(posedge clk) q <= d;
endmodule

module reg_child(input clk, input [2:0] a, input e, output reg [2:0] y, output reg z);
  wire [3:0] n = {e ? 1'b1 : 1'bz, a};
  wire [3:0] m;
  reg_stage u(clk, n, m);
  always @(posedge clk) begin
    y <= m[2:0];
    z <= m[3] & 1'b1;
  end
endmodule
