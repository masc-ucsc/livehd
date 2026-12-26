// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'n': one writer is an output that its module also reads
module echo_child(input d, en, output q, t);
  assign q = en ? d : 1'bz;
  assign t = q === 1'bz;
endmodule
module read_back(input [1:0] d, e, output [1:0] t, output y);
  wire n;
  echo_child u(d[0], e[0], n, t[0]);
  echo_child v(d[1], e[1], n, t[1]);
  assign y = n;
endmodule
