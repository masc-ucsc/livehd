// A child's pull resolves with the writers of the parent's net, and the kinds of target and value that a port converts.

module up_in(input d, output q);
  pullup (d);
  assign q = d;
endmodule

module down_in(input tri0 d, output q);
  assign q = d;
endmodule

module two_in(input [1:0] d, output [1:0] q);
  pullup (d[0]);
  pulldown (d[1]);
  assign q = d;
endmodule

module up_mid(input d, output q, r);
  up_in u(d, q);
  assign r = d;
endmodule

module drv1(input d, en, output q);
  assign q = en ? d : 1'bz;
endmodule

module drain(input a, b, output y);
  and (strong0, highz1) g(y, a, b);
endmodule

module narrow(input signed [1:0] a, output signed [1:0] q);
  assign q = a;
endmodule

// Every reader of the net sees the pull, also one level up.
module child_pull(input a, ea, output y, z, w, idle);
  wire n;
  up_mid u(n, y, z);
  assign n = ea ? ~a : 1'bz;
  assign w = n;
  assign idle = n === 1'bz;
endmodule

module child_pull_weak(input a, b, ea, output y, z);
  wire n;
  up_in u(n, y);
  assign (weak0, weak1) n = b;
  assign n = ea ? a : 1'bz;
  assign z = n;
endmodule

module child_pull_digits(input [1:0] a, input ea, output [1:0] y, z);
  wire [1:0] n;
  two_in u(n, y);
  assign n = ea ? a : 2'bz;
  assign z = n;
endmodule

module child_pulls_differ(input a, ea, output y, z, w);
  wire n;
  up_in u(n, y);
  down_in v(n, z);
  assign n = ea ? a : 1'bz;
  assign w = n;
endmodule

module child_pull_open(input a, output y, z, w);
  up_in u(, y);
  down_in v(.d(), .q(z));
  up_in t(a, w);
endmodule

module child_drains(input a, b, c, d, output y);
  drain u(a, b, y);
  drain v(c, d, y);
endmodule

module child_to_two_state(input d, en, output bit q, output r);
  bit w;
  drv1 u(d, en, q);
  drv1 v(d, en, w);
  assign r = w === 1'b0;
endmodule

module child_sign(input [1:0] a, output [3:0] y);
  narrow u(a, y);
endmodule

// The child writes its output bit by bit, or as a struct, so it leaves the child as several ports.
module split_out(input [2:0] a, d, output [2:0] q);
  assign q[0] = a[0] ^ d[0];
  assign q[1] = a[1] ^ d[1];
  assign q[2] = a[2] ^ d[2];
endmodule
typedef struct packed { logic [1:0] hi; logic lo; } fields_t;
module struct_out(input [2:0] a, output wire fields_t q);
  assign q = a;
endmodule
module child_split(input [2:0] a, d, input e, output [2:0] y, output [4:0] z);
  assign y = e ? a : 3'bz;
  split_out u(a, d, y);
  assign z[2:0] = e ? a : 3'bz;
  struct_out v(d, z[3:1]);
endmodule

// Nothing drives the output of the child, which copies a net without a writer.
module open_out(output [1:0] q);
  wire [1:0] p, r;
  assign p = r;
  assign q = p;
endmodule
module child_open(input [1:0] a, output [1:0] y, z, output idle);
  wire [1:0] n, m;
  tri1 [1:0] k;
  open_out u(n);
  open_out v(m);
  open_out w(k);
  assign n = a;
  assign y = n;
  assign z = k;
  assign idle = m === 2'bzz;
endmodule
