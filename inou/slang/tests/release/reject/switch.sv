// :set: compile.slang.inout_pair=true
// :code: unsupported-primitive
// :message: primitive 'tranif1' is not supported
module switch(inout a, b, input e);
  tranif1 (a, b, e);
endmodule
