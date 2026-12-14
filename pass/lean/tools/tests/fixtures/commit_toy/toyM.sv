// toyI's mutant (LIFT M3c's self-test): INC adds 2 when acc is 2; otherwise toyI, the toy profile's core
// A 2-bit machine (pc, acc); on a cycle where `go` is high it runs the instruction `imem` (the
// testbench's word at pc) with the load data `dmem` (its word at address acc), and reports it:
// rvfi_valid, and the commit record's words (c_*: pc, the order (a 2-bit count of the instructions
// reported before), mode 3, ixl 1, intr 0, word, access, load data under its mask, the register read
// (acc as register 1, for every instruction but HALT) and its value, register written, value, trap,
// next pc, halt). HALT (3) stops it. Other cycles are stalls.
// The refinement map's state (a_*) and the slots' constants (k*, z2) are outputs too.
module toyM(input clk, input go, input [1:0] imem, input [1:0] dmem,
            output rvfi_valid,
            output [1:0] c_pc, c_order, c_mode, c_ixl, c_intr, c_insn, c_addr, c_rmask, c_wmask, c_wdata, c_rdata,
            output [1:0] c_rs1, c_rs1v, c_rs2, c_rs2v, c_rd, c_value, c_trap, c_pcnext, c_halt,
            output [1:0] a_ph, a_pc, a_acc, a_ord, a_zero,
            output [1:0] k0, k1, k2, z2);
  reg [1:0] pc, acc, ord;
  reg halted;
  wire v = go && !halted;
  wire inc = imem == 2'd0, ld = imem == 2'd1, st = imem == 2'd2, hlt = imem == 2'd3;
  wire [1:0] val = inc ? acc + (acc == 2'd2 ? 2'd2 : 2'd1) : dmem;
  always @(posedge clk) begin
    if (v) begin
      ord <= ord + 2'd1;
      if (hlt) halted <= 1'b1;
      else begin
        pc <= pc + 2'd1;
        if (inc || ld) acc <= val;
      end
    end
  end
  assign rvfi_valid = v;
  assign c_pc = pc;
  assign c_order = ord;
  assign c_mode = 2'd3;
  assign c_ixl = 2'd1;
  assign c_intr = 2'd0;
  assign c_insn = imem;
  assign c_addr = ld ? acc : st ? pc : 2'd0;
  assign c_rmask = {1'b0, ld};
  assign c_wmask = {1'b0, st};
  assign c_wdata = st ? acc : 2'd0;
  assign c_rdata = ld ? dmem : 2'd0;
  assign c_rs1 = hlt ? 2'd0 : 2'd1;
  assign c_rs1v = hlt ? 2'd0 : acc;
  assign c_rs2 = 2'd0;
  assign c_rs2v = 2'd0;
  assign c_rd = {1'b0, inc || ld};
  assign c_value = (inc || ld) ? val : 2'd0;
  assign c_trap = {1'b0, hlt};
  assign c_pcnext = hlt ? 2'd0 : pc + 2'd1;
  assign c_halt = {1'b0, hlt};
  assign a_ph = halted ? 2'd3 : 2'd0;
  assign a_pc = halted ? 2'd0 : pc;
  assign a_acc = halted ? 2'd0 : acc;
  assign a_ord = ord;
  assign a_zero = 2'd0;
  assign k0 = 2'd0;
  assign k1 = 2'd1;
  assign k2 = 2'd2;
  assign z2 = 2'd0;
endmodule
