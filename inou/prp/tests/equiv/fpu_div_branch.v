// The operand fork of mascrtl code/fpu/rtl/fp_div64.v (payload narrowed to 8
// bits; a[8] is special_select): the input's retry is the selected branch's,
// exactly the hand-written equation.
module fpu_div_branch(input  [8:0] a, input a_valid, output a_retry,
                      output [7:0] prop, output prop_valid, input prop_retry,
                      output [7:0] sel,  output sel_valid,  input sel_retry);
  wire special_select = a[8];
  // The payload of the branch not taken is a don't-care (Pyrope leaves it
  // unwritten, 0sb?; the hand-written RTL drives it anyway).
  assign prop       = special_select ? a[7:0] : 8'bx;
  assign sel        = special_select ? 8'bx : a[7:0];
  assign prop_valid = a_valid && special_select;
  assign sel_valid  = a_valid && !special_select;
  assign a_retry    = (prop_retry && special_select) || (sel_retry && !special_select);
endmodule
