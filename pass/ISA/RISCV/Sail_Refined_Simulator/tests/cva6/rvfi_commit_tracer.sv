// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Per-commit RVFI trace for CVA6 (added next to the stock rvfi_tracer).
//
// For each commit port i, in port order within a cycle, if rvfi_i[i].valid or
// rvfi_i[i].trap is set, one line is written to the file named by the plusarg
// +rvfi_trace=<file> (default rvfi_trace.txt):
//
//   order=<dec> valid=<0|1> trap=<0|1> cause=<hex> intr=<hex> mode=<dec>
//   pc=<hex16> insn=<hex8> rd=<dec> rd_wdata=<hex16> mem_addr=<hex16>
//   mem_rmask=<hex2> mem_wmask=<hex2> mem_wdata=<hex16> mem_rdata=<hex16>
//   pc_wdata=<hex16>
//
// (all on one line).  Notes:
//  - cva6_rvfi.sv (at aa4f5a54) does not drive rvfi.order or rvfi.pc_wdata.
//    `order` here is a running count of the lines written (starting at 0), so
//    it is strictly increasing over the file.  `pc_wdata` is the pc of the
//    next line written (each line is held back until the next reported commit
//    arrives); the last line of a run gets 0.
//  - cva6_rvfi.sv sets trap = exception && !cause[31], so on RV64 an interrupt
//    is also a line (valid=0 trap=1, cause with bit 63 set, pc/insn of the
//    interrupted instruction, which did not execute).
//  - pc and mem_addr are sign-extended from VLEN to 64 bits, like the stock
//    tracer does for pc (a no-op for cv64a6_imafdc_sv39, where VLEN=64).
//    All other fields are printed as RVFI gives them.
//  - At the end of simulation a summary goes to stdout: number of lines,
//    cycles with a line on both commit ports, cycles with only port 1.

module rvfi_commit_tracer #(
  parameter config_pkg::cva6_cfg_t CVA6Cfg = config_pkg::cva6_cfg_empty,
  parameter type rvfi_instr_t = logic
)(
  input logic                                   clk_i,
  input logic                                   rst_ni,
  input rvfi_instr_t [CVA6Cfg.NrCommitPorts-1:0] rvfi_i
);

  int f;
  string fname;
  longint unsigned order_cnt;
  longint unsigned both_ports_cycles;
  longint unsigned only_upper_port_cycles;

  // the line held back until the next reported commit gives its pc_wdata
  bit          pend;
  logic [63:0] p_order;
  logic        p_valid, p_trap;
  logic [63:0] p_cause, p_intr;
  logic [1:0]  p_mode;
  logic [63:0] p_pc;
  logic [31:0] p_insn;
  logic [4:0]  p_rd;
  logic [63:0] p_rd_wdata, p_mem_addr, p_mem_wdata, p_mem_rdata;
  logic [7:0]  p_mem_rmask, p_mem_wmask;

  initial begin
    if (!$value$plusargs("rvfi_trace=%s", fname)) fname = "rvfi_trace.txt";
    f = $fopen(fname, "w");
    if (f == 0) $fatal(1, "rvfi_commit_tracer: cannot open %s", fname);
    order_cnt = 0;
    both_ports_cycles = 0;
    only_upper_port_cycles = 0;
    pend = 1'b0;
  end

  function automatic logic [63:0] sext_vlen(input logic [63:0] a);
    logic [63:0] r;
    for (int b = 0; b < 64; b++) r[b] = (b < CVA6Cfg.VLEN) ? a[b] : a[CVA6Cfg.VLEN-1];
    return r;
  endfunction

  task automatic emit_pending(input logic [63:0] next_pc);
    $fwrite(f,
      "order=%0d valid=%0d trap=%0d cause=%0h intr=%0h mode=%0d pc=%016h insn=%08h rd=%0d rd_wdata=%016h mem_addr=%016h mem_rmask=%02h mem_wmask=%02h mem_wdata=%016h mem_rdata=%016h pc_wdata=%016h\n",
      p_order, p_valid, p_trap, p_cause, p_intr, p_mode, p_pc, p_insn, p_rd, p_rd_wdata,
      p_mem_addr, p_mem_rmask, p_mem_wmask, p_mem_wdata, p_mem_rdata, next_pc);
  endtask

  always @(posedge clk_i) begin
    if (rst_ni) begin
      int nrep;
      nrep = 0;
      for (int i = 0; i < CVA6Cfg.NrCommitPorts; i++) begin
        if (rvfi_i[i].valid || rvfi_i[i].trap) begin
          logic [63:0] pc64;
          pc64 = sext_vlen(64'(rvfi_i[i].pc_rdata));
          if (pend) emit_pending(pc64);
          pend        = 1'b1;
          p_order     = order_cnt;
          p_valid     = rvfi_i[i].valid;
          p_trap      = rvfi_i[i].trap;
          p_cause     = 64'(rvfi_i[i].cause);
          p_intr      = 64'(rvfi_i[i].intr);
          p_mode      = rvfi_i[i].mode;
          p_pc        = pc64;
          p_insn      = rvfi_i[i].insn;
          p_rd        = rvfi_i[i].rd_addr;
          p_rd_wdata  = 64'(rvfi_i[i].rd_wdata);
          p_mem_addr  = sext_vlen(64'(rvfi_i[i].mem_addr));
          p_mem_rmask = 8'(rvfi_i[i].mem_rmask);
          p_mem_wmask = 8'(rvfi_i[i].mem_wmask);
          p_mem_wdata = 64'(rvfi_i[i].mem_wdata);
          p_mem_rdata = 64'(rvfi_i[i].mem_rdata);
          order_cnt   = order_cnt + 1;
          nrep        = nrep + 1;
        end
      end
      if (CVA6Cfg.NrCommitPorts > 1) begin
        if (nrep > 1) both_ports_cycles = both_ports_cycles + 1;
        if (nrep == 1 && !(rvfi_i[0].valid || rvfi_i[0].trap))
          only_upper_port_cycles = only_upper_port_cycles + 1;
      end
    end
  end

  final begin
    if (pend) emit_pending(64'h0);
    $fclose(f);
    $display("*** [rvfi_commit_tracer] lines=%0d cycles_with_2_lines=%0d cycles_with_only_port1=%0d",
             order_cnt, both_ports_cycles, only_upper_port_cycles);
  end

endmodule
