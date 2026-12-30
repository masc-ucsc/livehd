// Assert reset between rising edges after the registers have captured data.
module tb;
  reg clk = 0, rst_n = 1;
  reg [79:0] data = 80'h12345678;
  wire [31:0] status;
  wire [79:0] wide;
  wire [7:0] last, queued;
  async_reset_override dut(.*);

  initial begin
    #1 clk = 1;
    #1 clk = 0;
    if ({status, wide, last, queued} !== {data[31:0], data, data[7:0], data[7:0]})
      $fatal(1, "data capture");
    #1 rst_n = 0;
    #1 if ({status, wide, last, queued} !== {32'd3, 80'hff1ab4ffffffffffffff, 8'h42, 8'ha5})
      $fatal(1, "asynchronous reset");
    $finish;
  end
endmodule
