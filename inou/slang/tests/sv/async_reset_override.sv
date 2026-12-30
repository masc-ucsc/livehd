// One reset arm can set defaults and override individual fields. The last
// write to each bit wins, including a whole write after a slice.
// :test: roundtrip_sim
// :verilog_re: always @\(posedge clk or negedge rst_n
// :verilog_not_re: always @\(posedge clk[[:space:]]*\)
module async_reset_override (
  input logic clk, rst_n,
  input logic [79:0] data,
  output logic [31:0] status,
  output logic [79:0] wide,
  output logic [7:0] last, queued
);
  typedef enum logic [1:0] {idle = 0, active = 3} mode_t;
  typedef struct packed {
    logic [29:0] payload;
    mode_t mode;
  } status_t;
  status_t state_q;
  assign status = state_q;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state_q      <= '0;
      state_q.mode <= active;
    end else begin
      state_q <= status_t'(data[31:0]);
    end
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      wide         <= '1;
      wide[71:56]  <= 16'h1234;
      wide[67:60]  <= 8'hab;
      last[3:0]    <= '1;
      last         <= 8'h42;
    end else begin
      wide    <= data;
      last    <= data[7:0];
    end
  end

  // The nonblocking update takes effect after the blocking assignment.
  always @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      queued[3:0] <= 4'h5;
      queued = 8'ha0;
    end else begin
      queued <= data[7:0];
    end
  end
endmodule
