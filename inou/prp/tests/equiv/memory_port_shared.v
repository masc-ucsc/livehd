// Golden for memory_port_shared: every read sees the writes above it in the
// source, written as explicit bypasses.
module memory_port_shared (
  input        clock,
  input  [1:0] op,
  input        w0,
  input        w1,
  input        w2,
  input  [2:0] a,
  input  [2:0] b,
  input  [2:0] c,
  input  [7:0] d,
  input  [7:0] e,
  input  [7:0] f,
  output [7:0] qm,
  output [7:0] qn0,
  output [7:0] qn1,
  output [7:0] qo,
  output [7:0] qp
);
  reg [7:0] m[7:0];
  reg [7:0] n[7:0];
  reg [7:0] o[7:0];
  reg [7:0] p[7:0];
  wire      o2 = w2 && !w0;

  always @(posedge clock) begin
    if (op == 2'd3) m[a ^ b] <= d;
    if (w0) n[a] <= d;
    if (w1) n[c] <= e;
    if (w0) o[a] <= d;
    if (w1) o[b] <= e;
    if (o2) o[c] <= f;
    if (w1) p[a] <= f;
  end

  assign qm  = op == 2'd0 ? m[a] : op == 2'd1 ? m[b] : op == 2'd2 ? m[c] : 8'd0;
  assign qn0 = w0 ? 8'd0 : n[b];
  assign qn1 = w1 ? 8'd0 : w0 ? d : n[a];
  assign qo  = o2 ? f : (w1 && b == c) ? e : (w0 && a == c) ? d : o[c];
  assign qp  = w2 ? p[c] : (w1 && a == b) ? f : p[b];
endmodule
