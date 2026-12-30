// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "calibration.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <numeric>
#include <sstream>
#include <tuple>

#include "rapidjson/document.h"
#include "rapidjson/istreamwrapper.h"
#include "rapidjson/ostreamwrapper.h"
#include "rapidjson/writer.h"

namespace livehd::placement {
bool Calibration::tight() const {
  // Require broad pressure before changing the entire core. Sparse
  // exceptions stay local. Site pressure alone can be harmless.
  uint64_t cells = 0, hot = 0, crowded = 0, critical = 0;
  for (const auto& [id, c] : observed) {
    cells += c.cells;
    hot += c.hot;
    crowded += c.crowded;
    critical += c.critical;
  }
  return cells >= 100 && (100 * hot >= cells || (5 * crowded >= 2 * cells && 2 * critical >= cells));
}

bool Calibration::prefer(const Point& a, const Point& b) const {
  const auto rank = [&](const Point& p) {
    // A negative slack always loses to a smaller deficit, even over budget.
    // When both goals are met use any remaining area for frequency.
    const bool fits = area_limit > 0 && p.area > 0 && p.area <= area_limit;
    const auto score = p.slack ? (fits ? *p.slack : std::min(0., *p.slack)) : -std::numeric_limits<double>::infinity();
    return std::tuple{p.passed, p.detailed, score, -p.area, p.target};
  };
  return rank(a) > rank(b);
}

std::optional<double> Calibration::seed(double lo, double hi, bool detailed) const {
  // Newest measurement per target, with detailed routing taking
  // precedence over a subsequent GR-only probe at that target.
  std::map<double, const Point*> latest;
  for (const auto& p : history) {
    if (p.target < lo || p.target > hi) {
      continue;
    }
    auto& entry = latest[p.target];
    if (!entry || p.detailed || !entry->detailed) {
      entry = &p;
    }
  }
  // Resume an interrupted backoff below the first failed detailed point.
  // Filter estimates before ranking so that a lower GR pass still helps.
  // A real success at any density wins on a nonmonotonic curve.
  std::optional<double> failed;
  std::optional<double> dr_failed;
  const Point* best = nullptr;
  for (const auto& [target, p] : latest) {
    if (!p->passed) {
      if (!failed) {
        failed = target;
      }
      if (p->detailed && !dr_failed) {
        dr_failed = target;
      }
    } else if ((p->detailed || !dr_failed) && (!best || prefer(*p, *best))) {
      best = p;
    }
  }
  if (best) {
    // A GR probe cannot confirm DR. Leave headroom if the probe was tight.
    if (detailed && !best->detailed && best->slack && *best->slack < 0 && best->tight) {
      return std::max(lo, best->target - .05);
    }
    return best->target;
  }
  if (failed) {
    return std::midpoint(lo, *failed);
  }
  return {};
}

// Refine around a measured point on either side. Failure on one side
// limits the step on that side only. Never fit a monotone delay model.
std::optional<double> Calibration::neighbor(double best, double lo, double hi, double tolerance, bool detailed) const {
  bool met = true;
  bool found = false;
  for (auto it = history.rbegin(); it != history.rend(); ++it) {
    if (it->detailed != detailed) {
      continue;
    }
    if (std::abs(best - it->target) < 1e-6) {
      if (!found) {
        met = !it->slack || (*it->slack >= 0 && !(area_limit > 0 && it->area > 0 && it->area <= area_limit));
        found = true;
      }
    } else if (it->target < best) {
      lo = std::max(lo, it->target);
    } else {
      hi = std::min(hi, it->target);
    }
  }
  for (const double bound : {met ? hi : lo, met ? lo : hi}) {
    if (met && bound < best) {
      continue;
    }
    if (std::abs(bound - best) > std::max(tolerance, .0002)) {
      return best + std::clamp((bound - best) / 2, -.05, .05);
    }
  }
  return {};
}

void Calibration::begin() {
  owners.clear();
  critical_cells.clear();
  observed.clear();
  stressed.clear();
  failed_nets = blocked_ports = 0;
  measured = false;
  padded = 0;
}

double Calibration::spread(const std::string& name) const {
  auto it = owners.find(name);
  if (it == owners.end()) {
    return 0;
  }
  if (roomy.contains(it->second)) {
    return 1;
  }
  auto c = prior.find(it->second);
  return c == prior.end() ? 0 : c->second.spread;
}

bool Calibration::wants_room(const std::string& name) const {
  if (escapes.contains(name)) {
    return true;
  }
  const auto it = roomy.empty() ? owners.end() : owners.find(name);
  return it != owners.end() && roomy.contains(it->second);
}

// A failed GR verdict never reaches the detailed router. Keep its pressure
// by synthesis color, not by tile index: the next grid has different bounds.
void Calibration::observe_congestion(const physical::Floorplan& frame, std::span<const double> pressure, std::span<const unsigned> distance) {
  observed.clear();
  stressed.clear();
  measured = false;
  for (size_t i = 0; i < std::min(pressure.size(), frame.components.size()); ++i) {
    const auto owner = owners.find(frame.components[i].name.str());
    if (owner == owners.end()) {
      continue;
    }
    auto& c = observed[owner->second];
    ++c.cells;
    if (pressure[i] > 1 || (i < distance.size() && distance[i] == 0)) {
      ++c.hot;
      stressed.insert(owner->first);
    }
  }
  for (auto& [id, c] : observed) {
    // At most one full reserve, reached when a quarter of a color
    // competes for congested edges. Discount isolated small samples.
    c.spread = std::min(1., 4. * c.hot / std::max(16u, c.cells));
  }
  measured = !observed.empty();
}

double Calibration::macro_reserve(double utilization) const {
  if (utilization <= 0 || initial_utilization < 1.1 * utilization) {
    return 0;
  }
  // Spend at most a quarter of the extra room on local density relief,
  // capped at 5% of each color's standard-cell area.
  return std::min(.05, .25 * (initial_utilization / utilization - 1));
}

void Calibration::observe(const physical::Floorplan& frame, const gcell::Hints& grid, const std::filesystem::path& feedback) {
  // Reuse the router's observations. No additional maze searches. Only
  // exceptional DR nets need storage. Attribute endpoints to their owners.
  std::unordered_map<std::string, bool> difficult;
  failed_nets = blocked_ports = 0;
  if (!feedback.empty()) {
    std::set<std::string_view> ports;
    for (const auto& terminal : frame.terminals) {
      ports.emplace(terminal.name);
    }
    std::ifstream in(feedback);
    std::string line;
    std::getline(in, line);
    while (std::getline(in, line)) {
      std::istringstream row(line);
      std::string name, field, status;
      double hpwl = 0, wire = 0;
      std::getline(row, name, '\t');
      unsigned pins = 0;
      if (!(row >> pins >> hpwl)) {
        continue;
      }
      row.get();
      std::getline(row, status, '\t');
      if (status == "failed") {
        ++failed_nets;
        std::string pin, reason;
        std::getline(row, pin, '\t');
        std::getline(row, reason, '\t');
        // An inaccessible boundary terminal is not evidence against
        // every color connected to the net. Keep that advice separate.
        if (ports.contains(pin) && (reason == "no-candidates" || reason == "root-blocked" || reason == "source-blocked")) {
          ++blocked_ports;
          continue;
        }
        difficult[name] = true;
      } else {
        for (int col = 4; col <= 10; ++col) {
          std::getline(row, field, '\t');
        }
        // Fanout trees naturally exceed their bounding box. Short nets
        // can also spend most of their wire just reaching pin access.
        if (row >> wire && pins == 2 && hpwl > 0 && wire > hpwl * 1.5 && wire - hpwl > std::min(grid.tile_w, grid.tile_h)) {
          difficult[name] = false;
        }
      }
    }
  }
  observed.clear();
  stressed.clear();
  measured = true;
  // A zero-overflow guide may still leave too little room to escape
  // individual pins. Compare local site demand with the available rows.
  std::vector<double> used(grid.site_capacity.size(), 0);
  if (!frame.rows.empty() && frame.rows.front().step > 0 && !used.empty()) {
    const auto step = frame.rows.front().step;
    auto height = grid.tile_h;
    for (const auto& row : frame.rows) {
      if (row.y > frame.rows.front().y) {
        height = std::min<int64_t>(height, row.y - frame.rows.front().y);
      }
    }
    for (const auto& cell : frame.components) {
      const auto it = grid.cells.find(cell.name.str());
      if (height > 0 && it != grid.cells.end() && size_t(it->second) < used.size() && cell.place.height <= 4 * height) {
        used[it->second] += double(cell.place.width) * cell.place.height / (double(step) * height);
      }
    }
  }
  for (const auto& [instance, tile] : grid.cells) {
    auto owner = owners.find(instance);
    if (owner == owners.end() || tile < 0) {
      continue;
    }
    auto& c = observed[owner->second];
    ++c.cells;
    const auto high = [tile](const auto& values) { return size_t(tile) < values.size() && values[tile] >= .95; };
    const bool hot = high(grid.util_h) || high(grid.util_v);
    const bool crowded = size_t(tile) < used.size() && used[tile] > 0 && used[tile] >= .90 * grid.site_capacity[tile];
    c.hot += hot;
    c.crowded += crowded;
    c.critical += critical_cells.contains(instance);
    if (hot && !critical_cells.contains(instance)) {
      stressed.insert(instance);
    }
  }
  for (const auto& net : frame.nets) {
    const auto name = net.name.str();
    const auto guide = grid.nets.find(name);
    auto dr = difficult.find(name);
    if (guide == grid.nets.end() && dr == difficult.end()) {
      continue;
    }
    const bool maze = guide != grid.nets.end() && guide->second.no_pattern;
    const bool failed = dr != difficult.end() && dr->second;
    for (const auto& pin : net.connections) {
      auto owner = owners.find(pin.instance.str());
      if (owner == owners.end()) {
        continue;
      }
      auto& c = observed[owner->second];
      ++c.pins;
      c.maze += maze;
      c.failed += failed;
      c.detours += !failed && dr != difficult.end();
      if (failed || ((maze || dr != difficult.end()) && !critical_cells.contains(owner->first))) {
        stressed.insert(owner->first);
      }
    }
  }
  for (auto& [id, c] : observed) {
    // A failed escape always deserves attention. Discount sparse evidence
    // for softer symptoms. Decay old pressure when the new route is easy.
    const double tight = (double(c.hot) + .5 * c.crowded) / std::max(8u, c.cells);
    const double hard = double(c.maze + c.detours) / std::max(16u, c.pins);
    // A crowded color with a few isolated escapes is common even in
    // clean routes. Detours alone can be due to pin geometry. Require
    // corroborating site pressure and discount tiny sample sizes.
    const double busy_tracks = double(c.hot) / std::max(64u, c.cells);
    const bool crowded = c.cells && c.crowded >= .5 * c.cells;
    const double escapes_per_pin = (double(c.maze) + (crowded ? c.detours : 0u)) / std::max(64u, c.pins);
    const bool difficult_pins = busy_tracks >= .05 || escapes_per_pin >= .10;
    const double pressure = c.failed ? 1. : difficult_pins ? std::clamp(tight + 2 * hard - .15, 0., 1.) : 0.;
    auto prev = prior.find(id);
    c.spread = prev == prior.end() || c.failed ? pressure : .5 * (prev->second.spread + pressure);
  }
}

void Calibration::load(const std::filesystem::path& file, const std::string& key) {
  std::ifstream in(file);
  if (!in) {
    return;
  }
  rapidjson::IStreamWrapper stream(in);
  rapidjson::Document doc;
  doc.ParseStream(stream);
  if (!doc.IsObject() || !doc.HasMember("identity") || !doc["identity"].IsString() || doc["identity"].GetString() != key || !doc.HasMember("trials")
      || !doc["trials"].IsArray() || !doc.HasMember("colors") || !doc["colors"].IsObject() || !doc.HasMember("escapes") || !doc["escapes"].IsArray()) {
    return;
  }
  Calibration state;
  state.area_limit = area_limit;
  for (const auto& p : doc["trials"].GetArray()) {
    if (!p.IsObject() || !p.HasMember("target") || !p["target"].IsNumber() || !p.HasMember("dr") || !p["dr"].IsBool() || !p.HasMember("passed")
        || !p["passed"].IsBool() || !p.HasMember("area_um2") || !p["area_um2"].IsNumber() || !p.HasMember("setup_ps")
        || !(p["setup_ps"].IsNull() || p["setup_ps"].IsNumber())) {
      return;
    }
    Point point{p["target"].GetDouble(), p["dr"].GetBool(), p["passed"].GetBool(), p["area_um2"].GetDouble(), {}};
    if (!(point.target > 0 && point.target < 1) || point.area < 0) {
      return;
    }
    if (p["setup_ps"].IsNumber()) {
      point.slack = p["setup_ps"].GetDouble();
    }
    point.tight = p.HasMember("tight") && p["tight"].IsBool() && p["tight"].GetBool();
    state.history.push_back(point);
  }
  for (const auto& row : doc["colors"].GetObject()) {
    const auto& c = row.value;
    if (!c.IsObject() || !c.HasMember("spread") || !c["spread"].IsNumber() || c["spread"].GetDouble() < 0 || c["spread"].GetDouble() > 1) {
      return;
    }
    auto& color = state.prior[row.name.GetString()];
    color.spread = c["spread"].GetDouble();
    const auto count = [&](const char* field) { return c.HasMember(field) && c[field].IsUint() ? c[field].GetUint() : 0; };
    color.cells = count("cells");
    color.pins = count("pins");
    color.hot = count("saturated_cells");
    color.crowded = count("crowded_cells");
    color.critical = count("critical_cells");
    color.maze = count("maze_pins");
    color.detours = count("detour_pins");
    color.failed = count("failed_pins");
  }
  for (const auto& name : doc["escapes"].GetArray()) {
    if (!name.IsString()) {
      return;
    }
    state.escapes.emplace(name.GetString());
  }
  state.planned_pins = doc.HasMember("planned_pins") && doc["planned_pins"].IsBool() && doc["planned_pins"].GetBool();
  state.reused = true;
  *this = std::move(state);
}

void Calibration::save(const std::filesystem::path& file, const std::string& key) const {
  const auto tmp = file.string() + ".tmp";
  std::ofstream out(tmp);
  out.exceptions(std::ios::badbit | std::ios::failbit);
  rapidjson::OStreamWrapper stream(out);
  rapidjson::Writer<rapidjson::OStreamWrapper> w(stream);
  w.StartObject();
  w.Key("identity");
  w.String(key.c_str());
  w.Key("reused");
  w.Bool(reused);
  w.Key("planned_pins");
  w.Bool(planned_pins);
  w.Key("failed_nets");
  w.Uint(failed_nets);
  w.Key("blocked_ports");
  w.Uint(blocked_ports);
  w.Key("padded_cells");
  w.Uint(padded);
  w.Key("trials");
  w.StartArray();
  for (size_t i = history.size() > 32 ? history.size() - 32 : 0; i < history.size(); ++i) {
    const auto& p = history[i];
    w.StartObject();
    w.Key("target");
    w.Double(p.target);
    w.Key("dr");
    w.Bool(p.detailed);
    w.Key("tight");
    w.Bool(p.tight);
    w.Key("passed");
    w.Bool(p.passed);
    w.Key("area_um2");
    w.Double(std::isfinite(p.area) ? p.area : 0);
    w.Key("setup_ps");
    if (p.slack) {
      w.Double(*p.slack);
    } else {
      w.Null();
    }
    w.EndObject();
  }
  w.EndArray();
  w.Key("colors");
  w.StartObject();
  for (const auto& [id, c] : measured ? observed : prior) {
    w.Key(id.c_str());
    w.StartObject();
    w.Key("cells");
    w.Uint(c.cells);
    w.Key("pins");
    w.Uint(c.pins);
    w.Key("saturated_cells");
    w.Uint(c.hot);
    w.Key("crowded_cells");
    w.Uint(c.crowded);
    w.Key("critical_cells");
    w.Uint(c.critical);
    w.Key("maze_pins");
    w.Uint(c.maze);
    w.Key("detour_pins");
    w.Uint(c.detours);
    w.Key("failed_pins");
    w.Uint(c.failed);
    w.Key("spread");
    w.Double(c.spread);
    w.EndObject();
  }
  w.EndObject();
  w.Key("escapes");
  w.StartArray();
  for (const auto& name : measured ? stressed : escapes) {
    w.String(name.c_str());
  }
  w.EndArray();
  w.EndObject();
  out.close();
  std::filesystem::rename(tmp, file);
}
}  // namespace livehd::placement
