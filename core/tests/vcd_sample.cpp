// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// vcd_sample.cpp
#include "vcd_sample.hpp"

#include <format>
#include <iostream>
#include <print>

Vcd_sample::Vcd_sample(size_t n_buckets) : Vcd_reader(n_buckets) {}

Vcd_sample::~Vcd_sample() {
  std::cout << "=== sample parity results ===\n";
  for (auto& [sig, p] : parity_) {
    std::print("  {} : {}\n", sig, p);
  }
}

void Vcd_sample::on_value(const std::string& hier_name, std::string_view /*val*/) {
  //  only for signals whose name begins with "foo,"
  if (hier_name.find("uart") != std::string_view::npos) {
    // toggle parity
    parity_[hier_name] = !parity_[hier_name];
  }
}

int main(int argc, char** argv) {
  Vcd_sample vs;
  if (!vs.open(argc > 1 ? argv[1] : "foo_signals.vcd")) {
    return 1;
  }
  vs.process();
  // destructor prints parity summary

  return 0;
}
