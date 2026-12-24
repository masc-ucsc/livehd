// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "Vbank_feedback.h"

int main() {
  Vbank_feedback dut;
  auto cycle = [&dut](int fill, int x) {
    dut.clock = 0;
    dut.addr  = 2;
    dut.fill  = fill;
    dut.x     = x;
    dut.eval();
    dut.clock = 1;
    dut.eval();
    return dut.data;
  };
  return cycle(1, 3) != 0x0403 || cycle(0, 9) != 0x0a03;
}
