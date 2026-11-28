/*
Positive control: the base as cgen emits it (the storage register of `m`
is `__lhdmem_h6d_e_data`). Refuted when the storage flop started free.
*/
module top(
   input clk
  ,input rst_a
  ,input scan
  ,input we
  ,input [1:0] wa
  ,input [7:0] wd
  ,input [1:0] ra
  ,output reg [7:0] rd
  ,output reg [31:0] all
);
reg and_60;
reg eq_68;
reg [3:0][7:0] __lhdmem_h6d_e_data;
initial begin
  __lhdmem_h6d_e_data[0] = 8'h5a;
  __lhdmem_h6d_e_data[1] = 8'h5a;
  __lhdmem_h6d_e_data[2] = 8'h5a;
  __lhdmem_h6d_e_data[3] = 8'h5a;
end
always @(posedge clk or posedge eq_68) begin
  if (eq_68) begin
    __lhdmem_h6d_e_data[0] <= 8'h5a;
    __lhdmem_h6d_e_data[1] <= 8'h5a;
    __lhdmem_h6d_e_data[2] <= 8'h5a;
    __lhdmem_h6d_e_data[3] <= 8'h5a;
  end else begin
    if (and_60) __lhdmem_h6d_e_data[wa] <= wd;
  end
end
always_comb begin
  and_60 = (rst_a | scan) & we;
  eq_68 = ((1'((rst_a | scan))) == (('sb0)));
end
always_comb begin
  rd = __lhdmem_h6d_e_data[ra];
  all = {__lhdmem_h6d_e_data[3], __lhdmem_h6d_e_data[2], __lhdmem_h6d_e_data[1], __lhdmem_h6d_e_data[0]};
end
endmodule
