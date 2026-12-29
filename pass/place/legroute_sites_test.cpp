// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "legroute_test_frame.hpp"

namespace livehd::placement {
namespace {
class Site_room_test : public ::testing::Test {
protected:
  Legroute_test_frame f;
  Legroute_options opt;

  Site_room_test() {
    opt.clock_charge = false;
    opt.hard_pin_limit = 0;
  }
  // The same cell around the same center, with another master.
  physical::Component with(physical::Component cell, const std::string& master) const {
    const auto width = std::llround(f.tech.macros.at(master).width * f.tech.dbu);
    cell.place.x += (cell.place.width - width) / 2;
    cell.place.width = width;
    cell.macro = master;
    return cell;
  }
  Legroute_plan_report plan(ph::Floorplan frame) const { return legroute_plan(f.tech, frame, f.timing, opt); }
};

// Cells get wider one after the other for as long as they fit. The plan has to agree on both sides of the limit.
TEST_F(Site_room_test, EndsWhereThePlanFindsTheCellsTooDense) {
  const auto base = f;
  for (const bool margins : {false, true}) {
    SCOPED_TRACE(margins);
    f = base;
    auto& tall = f.tech.macros["tall"] = f.tech.macros.at("dff");
    tall.height *= 2;
    f.fp.components[f.cell("tall", 1000, 500)].place.status = ph::Status::FIXED;  // its sites are no supply, and it is no cell to place
    f.fp.components[f.cell("dff", 8000, 0)].place.status = ph::Status::FIXED;
    if (margins) {
      auto& ram = f.tech.macros["ram"];
      ram.klass = "BLOCK";
      ram.width = 2;
      ram.height = 1;
      f.fp.components[f.cell("ram", 4000, 1500)].place.status = ph::Status::FIXED;
      opt.macro_halo_x_dbu = opt.macro_halo_y_dbu = 500;
      opt.margin_repeaters = true;
    }
    const auto first = f.fp.components.size();
    for (int row = 0; row < 16; ++row) {
      for (int x = 40 * (row % 3); x + 150 <= 10000; x += 120) {  // across the borders of the gcells
        const int y = 250 * row;
        const bool beside = margins && x + 100 > 3500 && x < 6500 && y + 250 > 1000 && y < 3000;
        if (!beside) {
          f.cell("inv", x, y);
        } else if (x % 3 == 0 && (x + 125 < 4000 || x > 6025 || y + 250 <= 1500 || y >= 2500)) {  // beside the macro there are only repeaters
          f.fp.components[f.cell("inv", x, y)].name = std::string(gcell::kRepeater_prefix) + std::to_string(f.fp.components.size());
        }
      }
    }
    ASSERT_EQ(plan(f.fp).density_full_gcells, 0u);
    Site_room room(f.tech, f.fp, opt);
    std::vector<size_t> refused;
    size_t wider = 0;
    for (size_t c = first; c < f.fp.components.size(); ++c) {
      const auto was = f.fp.components[c], now = with(was, "nand");
      if (room.fits(was, now)) {
        room.change(was, now);
        f.fp.components[c] = now;
        ++wider;
      } else {
        refused.push_back(c);
      }
    }
    EXPECT_GT(wider, 200u);
    ASSERT_GT(refused.size(), 200u);
    const auto full = plan(f.fp);
    EXPECT_EQ(full.density_full_gcells, 0u);
    EXPECT_GT(full.density_peak, .995);
    for (size_t i = 0; i < refused.size(); i += refused.size() / 5) {
      auto frame = f.fp;
      frame.components[refused[i]] = with(frame.components[refused[i]], "nand");
      EXPECT_GT(plan(frame).density_full_gcells, 0u) << frame.components[refused[i]].name.str();
    }
  }
}

TEST_F(Site_room_test, LetsATooDensePlaceOnlyGetEmptier) {
  for (int i = 0; i < 900; ++i) {
    f.cell("inv", 100 * (i % 20), 250 * (i / 20 % 10));  // all on the left, some twice
  }
  const auto alone = f.fp.components[f.cell("inv", 9000, 3000)];
  ASSERT_GT(plan(f.fp).density_full_gcells, 0u);
  auto& narrow = f.tech.macros["narrow"] = f.tech.macros.at("inv");
  narrow.width /= 2;
  Site_room room(f.tech, f.fp, opt);
  const auto crowded = f.fp.components.front();
  EXPECT_FALSE(room.fits(crowded, with(crowded, "nand")));
  EXPECT_TRUE(room.fits(crowded, crowded));
  EXPECT_TRUE(room.fits(crowded, with(crowded, "narrow")));
  EXPECT_TRUE(room.fits(alone, with(alone, "nand")));
}
}  // namespace
}  // namespace livehd::placement
