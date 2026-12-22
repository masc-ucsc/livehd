module tuple_compare_named(
  input clock, input reset,
  input [3:0] \p.addr , input [2:0] \p.len , input [3:0] \r.addr , input [2:0] \r.len , input en,
  output [3:0] \o.addr , output [2:0] \o.len , output same, output moved, output back);
  reg [3:0] \held.addr ;
  reg [2:0] \held.len ;
  wire [6:0] p = {\p.addr , \p.len };
  wire [6:0] r = {\r.addr , \r.len };
  wire [6:0] o = en ? p : r;
  assign {\o.addr , \o.len } = o;
  assign same = p == r;
  assign moved = {\held.addr , \held.len } != p;
  assign back = o == r;
  always @(posedge clock) begin
    if (reset) begin
      \held.addr <= 4'd0; \held.len <= 3'd0;
    end else if (en) begin
      \held.addr <= \p.addr ; \held.len <= \p.len ;
    end
  end
endmodule
