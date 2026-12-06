// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <filesystem>

#include "pass/place/place.hpp"
#include "pass/route/route.hpp"

namespace lhd {
std::string steps_write_access(const std::filesystem::path& file, const std::vector<livehd::routing::Net_access>& access,
                               const livehd::physical::Floorplan& fp);
std::vector<livehd::routing::Net_access> steps_read_access(const std::filesystem::path&       file,
                                                           const livehd::physical::Floorplan& fp);
std::string steps_write_clock_drivers(const std::filesystem::path& file, const livehd::placement::Clock_driver_pins& drivers,
                                      const livehd::physical::Floorplan& fp);
livehd::placement::Clock_driver_pins steps_read_clock_drivers(const std::filesystem::path&       file,
                                                              const livehd::physical::Floorplan& fp);
std::string steps_write_pin_locations(const std::filesystem::path& file, const livehd::physical::Pin_locations& pins,
                                      const livehd::physical::Floorplan& fp);
livehd::physical::Pin_locations steps_read_pin_locations(const std::filesystem::path& file, const livehd::physical::Floorplan& fp);
void steps_write_verify(const std::filesystem::path& file, const std::vector<livehd::routing::Verify_finding>& findings);
std::vector<livehd::routing::Verify_finding> steps_read_verify(const std::filesystem::path& file);
}  // namespace lhd
