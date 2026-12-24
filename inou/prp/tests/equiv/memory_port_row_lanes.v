// Golden for memory_port_row_lanes: nonblocking part selects in program order.
module memory_port_row_lanes (
  input         clock,
  input         we,
  input         wx,
  input  [1:0]  way,
  input  [4:0]  a,
  input  [5:0]  d,
  input  [23:0] e,
  input  [2:0]  ra,
  output [23:0] qs,
  output [23:0] qt,
  output [23:0] qu,
  output [23:0] qv
);
  reg [23:0] s[7:0];
  reg [23:0] t[7:0];
  reg [23:0] u[7:0];
  reg [23:0] v[7:0];

  always @(posedge clock) begin
    if (we) begin
      s[a[2:0]][way*6 +: 6] <= d;
      t[a[2:0]][way*6 +: 6] <= d;
      u[a[3:1]][11:0] <= e[11:0];
    end
    if (wx) begin
      u[a[3:1]][23:12] <= e[23:12];
      v[a[2:0]] <= e;
    end
    if (we) v[a[2:0]][11:6] <= d;
  end

  assign qs = s[ra];
  assign qt = t[ra];
  assign qu = u[ra];
  assign qv = v[ra];
endmodule
