// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "route_checkpoint.hpp"

#include "gtest/gtest.h"

namespace lhd {
TEST(RouteCheckpoint, PinLocationsComeBackAlsoForAPinThatLostItsNet) {
  livehd::physical::Floorplan fp;
  livehd::physical::Net net;
  net.name = "q";
  net.connections = {{"r0", "Q"}, {"PIN", "out"}};
  fp.nets.push_back(net);
  const livehd::physical::Pin_locations pins{
      { "r0:Q", {1.5, 2.25}},
      {  "out",      {0, 7}},
      {"r0:QN", {3, 1. / 3}},
      {   "in",    {-4, 0.5}}
  };
  const auto file = std::filesystem::path(testing::TempDir()) / "pin_locations.bin";
  steps_write_pin_locations(file, pins, fp);
  EXPECT_EQ(steps_read_pin_locations(file, fp), pins);
}
}  // namespace lhd
