// Latches whose controls only become constant once the instance tie-offs cross the hierarchy
// (lhd_abc_latch_const_test.sh). Each must leave synthesis as a constant, a wire, a mux or a
// plain latch cell, never as a native latch the placer cannot place.
module lat_rst(input en, input rst, input [3:0] d, input [3:0] r, output reg [3:0] q);
  always_latch if (rst) q <= r; else if (en) q <= d;
endmodule
module lat_rst5(input en, input rst, input [3:0] d, output reg [3:0] q);
  always_latch if (rst) q <= 4'd5; else if (en) q <= d;
endmodule
module lat_rstn5(input en, input rst_n, input [3:0] d, output reg [3:0] q);
  always_latch if (!rst_n) q <= 4'd5; else if (en) q <= d;
endmodule
module lat_rst5_enn(input en_n, input rst, input [3:0] d, output reg [3:0] q);
  always_latch if (rst) q <= 4'd5; else if (!en_n) q <= d;
endmodule

module latch_const_ctrl(input en, input rst, input [3:0] d, input [3:0] r,
    output [3:0] q_on, output [3:0] q_off, output [3:0] q_onv, output [3:0] q_open, output [3:0] q_shut,
    output [3:0] q_shutv, output [3:0] q_dc, output [3:0] q_keep);
  lat_rst5 u_on   (.en(en),   .rst(1'b1), .d(d),    .q(q_on));         // reset always asserted: 5
  lat_rst5 u_off  (.en(en),   .rst(1'b0), .d(d),    .q(q_off));        // reset never asserted: a plain latch
  lat_rst  u_onv  (.en(en),   .rst(1'b1), .d(d), .r(r), .q(q_onv));    // reset always asserted, variable value: r
  lat_rst5 u_open (.en(1'b1), .rst(rst),  .d(d),    .q(q_open));       // always open, live reset: rst ? 5 : d
  lat_rst5 u_shut (.en(1'b0), .rst(rst),  .d(d),    .q(q_shut));       // never open, constant reset value: 5
  lat_rst  u_shutv(.en(1'b0), .rst(rst),  .d(d), .r(r), .q(q_shutv));  // never open, variable value: a latch on rst
  lat_rst5 u_dc   (.en(en),   .rst(rst),  .d(4'd5), .q(q_dc));         // data equals the reset value: 5
  lat_rst5 u_keep (.en(en),   .rst(rst),  .d(4'd2), .q(q_keep));       // data differs from the reset value: state
endmodule

// The same shapes through an active-low reset and an active-low enable.
module latch_const_ctrl_n(input en, input rst, input [3:0] d,
    output [3:0] q_non, output [3:0] q_noff, output [3:0] q_nopen, output [3:0] q_nshut);
  lat_rstn5    u_non  (.en(en),     .rst_n(1'b0), .d(d), .q(q_non));    // reset held asserted: 5
  lat_rstn5    u_noff (.en(en),     .rst_n(1'b1), .d(d), .q(q_noff));   // reset held released: a plain latch
  lat_rst5_enn u_nopen(.en_n(1'b0), .rst(rst),    .d(d), .q(q_nopen));  // enable held open: rst ? 5 : d
  lat_rst5_enn u_nshut(.en_n(1'b1), .rst(rst),    .d(d), .q(q_nshut));  // enable held shut: 5
endmodule
