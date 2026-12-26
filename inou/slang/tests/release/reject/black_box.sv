// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'n': one writer is a cell without a body, which may release it
(* blackbox *) module cell_out(output q, input a);
endmodule
module black_box(input a, b, e, output y);
  wire n;
  cell_out u(.q(n), .a(a));
  assign n = e ? b : 1'bz;
  assign y = n;
endmodule
