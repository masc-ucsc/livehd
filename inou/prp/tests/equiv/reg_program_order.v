module reg_program_order(input clock, input reset, input en, input [7:0] d,
  output [7:0] first_rd, output [7:0] after, output [7:0] snap, output [7:0] cond, output [7:0] arm,
  output [7:0] bits, output [7:0] twice, output [7:0] fa, output fb, output [7:0] old,
  output [7:0] looped, output [7:0] meth);
  reg [7:0] r, c, p, w, \t.a , o, l, m;
  reg \t.b ;
  wire [7:0] r_n = r + d;
  wire [7:0] c_n = en ? d : c;
  wire [7:0] p_n = {p[7:4], d[3:0]};
  wire [7:0] w_n = w + d + d;
  wire [7:0] l_n = l + d + d + d;
  wire [7:0] m_n = m + d;
  assign first_rd = r;
  assign after  = r_n;
  assign snap   = r;
  assign cond   = c_n;
  assign arm    = c_n;
  assign bits   = p_n;
  assign twice  = w_n;
  assign fa     = d;
  assign fb     = \t.b ;
  assign old    = o;
  assign looped = l_n;
  assign meth   = m_n;
  always @(posedge clock) begin
    if (reset) begin
      r <= 0; c <= 0; p <= 0; w <= 0; \t.a  <= 1; \t.b  <= 0; o <= 0; l <= 0; m <= 0;
    end else begin
      r <= r_n; c <= c_n; p <= p_n; w <= w_n; \t.a  <= d; \t.b  <= en; o <= d; l <= l_n; m <= m_n;
    end
  end
endmodule
