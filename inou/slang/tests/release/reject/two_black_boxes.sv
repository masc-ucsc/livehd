// Two tri-state cells of a library on one wire: neither may be dropped.
// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'n': one writer is a cell without a body, which may release it
(* blackbox *) module cell_out(output q, input a, e);
endmodule
module two_black_boxes(input a, b, ea, eb, output y);
  wire n;
  cell_out u(.q(n), .a(a), .e(ea));
  cell_out v(.q(n), .a(b), .e(eb));
  assign y = n;
endmodule
