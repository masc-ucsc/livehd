// Two fields of one packed register reset independently between clock edges.
module member_reset_domains(input clk, input [1:0] resets, input [3:0] d, output [3:0] q);
  typedef struct packed {logic warm_n; logic cold_n;} resets_t;
  typedef struct packed {logic [1:0] warm; logic [1:0] cold;} state_t;
  resets_t ctrl;
  state_t state;
  assign ctrl = resets;
  always_ff @(posedge clk or negedge ctrl.warm_n)
    if (!ctrl.warm_n) state.warm <= 2'b01;
    else state.warm <= d[3:2];
  always_ff @(posedge clk or negedge ctrl.cold_n)
    if (!ctrl.cold_n) state.cold <= 2'b10;
    else state.cold <= d[1:0];
  assign q = state;
endmodule
