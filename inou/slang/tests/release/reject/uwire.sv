// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'n': a uwire takes one writer
module uwire_net(input a, b, output y);
  uwire n;
  assign n = a;
  assign n = b;
  assign y = n;
endmodule
