// :code: unsupported-release-form
// :message: an element of 'm' that can release is written at an index known only at run time
module runtime_element(input [1:0] a, input i, e, output [1:0] y, z);
  logic [1:0] m[1:0];
  always_comb begin
    m[0] = 2'bz;
    m[1] = 2'bz;
    m[i] = e ? a : 2'bz;
  end
  assign y = m[0];
  assign z = m[1];
endmodule
