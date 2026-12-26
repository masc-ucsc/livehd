// :code: unsupported-nettype
// :message: the net 'n' has a user-defined resolution function
module resolved(input logic [3:0] a, b, output logic [3:0] y);
  function automatic logic [3:0] any(input logic [3:0] d[]);
    any = 0;
    foreach (d[i]) any |= d[i];
  endfunction
  nettype logic [3:0] any_t with any;
  any_t n;
  assign n = a;
  assign n = b;
  assign y = n;
endmodule
