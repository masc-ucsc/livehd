// Golden for memory_port_tag_bank: one array per slice, half a tag per way. A
// write replaces the tag of every way in the mask; without a write the row is
// read. The arrays have the names of the memories in the flat Pyrope design, for
// the state-correspondence check.
module memory_port_tag_bank (
  input         clock,
  input  [3:0]  address,
  input  [11:0] value,
  input  [3:0]  write,
  output [47:0] data
);
  reg  [23:0] \ways.u_loop_0__li0.tags [15:0];
  reg  [23:0] \ways.u_loop_0__li1.tags [15:0];
  wire [23:0] l = \ways.u_loop_0__li0.tags [address];
  wire [23:0] h = \ways.u_loop_0__li1.tags [address];
  integer     way;

  always @(posedge clock) begin
    for (way = 0; way < 4; way = way + 1) begin
      if (write[way]) begin
        \ways.u_loop_0__li0.tags [address][way*6 +: 6]  <= value[5:0];
        \ways.u_loop_0__li1.tags [address][way*6 +: 6] <= value[11:6];
      end
    end
  end

  assign data = (write != 4'd0) ? 48'd0
              : {h[23:18], l[23:18], h[17:12], l[17:12], h[11:6], l[11:6], h[5:0], l[5:0]};
endmodule
