// 3f-fluid TG: the when-zero polarity of a token-region predicate. r holds while its condition is ONE
// (`nr = (sel == 3) ? r : ...`, the update in the else arm), so its root is 'if (!P) r = data' and
// both dispatchers (tb_llvm, lnast_llvm_run) must call its region kernel while P is ZERO. s is the
// usual polarity, for contrast. Two details keep the hold mux visible to the simulator:
//   - the hold mux has a second reader (o, p), so pass.enableopt does not turn it into a flop
//     enable (an enable always lowers as 'if (en) r = d', the positive polarity);
//   - the update is bitwise only, so the mux keeps the register's width (arithmetic widens the mux
//     and puts a mask between it and the register, which is not a hold).
// token_region_test.sh asserts both region kernels form (min_kept 2) and that
// LHD_SIM_LNAST_REGION_NAMES prints a '(when zero)' predicate.
module token_when_zero(input clk, input [3:0] sel, input [15:0] x, input [15:0] y, output [15:0] o, output [15:0] p);
  reg [15:0] r;
  reg [15:0] s;
  wire [15:0] nr = (sel == 4'd3) ? r : ((r ^ x) | ({r[14:0], r[15]} & y));
  wire [15:0] ns = (sel[1:0] != 2'd0) ? s : (({s[0], s[15:1]} ^ y) & (x | r));
  always @(posedge clk) begin
    r <= nr;
    s <= ns;
  end
  assign o = nr;
  assign p = ns ^ r;
endmodule
