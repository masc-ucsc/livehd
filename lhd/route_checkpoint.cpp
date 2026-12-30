// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "route_checkpoint.hpp"

#include <bit>
#include <cstring>
#include <fstream>
#include <unordered_set>

#include "absl/strings/str_split.h"
#include "file_utils.hpp"
#include "lhd.hpp"

namespace lhd {
namespace fs = std::filesystem;
namespace {
// ---- the route group's entry files (pass.route .. pass.route.hold_repair) --------------------------------------------
// A pin of the frame by position, not by name: the index of its net in the frame DEF and of the connection in that net.
// The router's landings (Outcome::access) and the clock driver pins are stored this way (access.bin, clock_drivers.bin);
// the names come back from the frame the entry holds.
struct Steps_frame_pins {
  std::unordered_map<std::string, uint32_t> net;                       // net name -> index (transient)
  std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> pin;  // connection label -> first (net, connection)
  explicit Steps_frame_pins(const livehd::physical::Floorplan& fp) {
    for (uint32_t n = 0; n < fp.nets.size(); ++n) {
      net.emplace(fp.nets[n].name.str(), n);
      for (uint32_t c = 0; c < fp.nets[n].connections.size(); ++c) {
        pin.emplace(livehd::physical::connection_label(fp.nets[n].connections[c]), std::pair{n, c});
      }
    }
  }
};
void steps_put(std::string& out, uint64_t v) { out.append(reinterpret_cast<const char*>(&v), sizeof v); }
uint64_t steps_get(std::string_view& in) {
  uint64_t v = 0;
  if (in.size() < sizeof v) {
    throw Lhd_error{"checkpoint", "truncated entry file", ""};
  }
  std::memcpy(&v, in.data(), sizeof v);
  in.remove_prefix(sizeof v);
  return v;
}
std::string steps_get_text(std::string_view& in, const fs::path& file) {
  const auto size = steps_get(in);
  if (in.size() < size) {
    throw Lhd_error{"checkpoint", "truncated entry file", file.string()};
  }
  const auto out = std::string(in.substr(0, size));
  in.remove_prefix(size);
  return out;
}
}  // namespace

// access.bin: the layer names, then per net its frame index and per landing (connection index, layer index, x, y).
// Empty return: written; otherwise why the landings cannot be stored exactly (the restart is then refused).
std::string steps_write_access(const fs::path& file, const std::vector<livehd::routing::Net_access>& access, const livehd::physical::Floorplan& fp) {
  const Steps_frame_pins pins(fp);
  std::vector<std::string> layers;
  std::map<std::string, uint64_t> layer_of;
  std::string body;
  steps_put(body, access.size());
  for (const auto& na : access) {
    const auto n = pins.net.find(na.net);
    if (n == pins.net.end()) {
      return "landing net " + na.net + " is not in the frame";
    }
    steps_put(body, n->second);
    steps_put(body, na.pins.size());
    const auto& conns = fp.nets[n->second].connections;
    for (const auto& pa : na.pins) {
      uint64_t c = 0;
      while (c < conns.size() && livehd::physical::connection_label(conns[c]) != pa.pin) {
        ++c;
      }
      if (c == conns.size()) {
        return "landing pin " + pa.pin + " is not a connection of net " + na.net;
      }
      const auto [it, added] = layer_of.emplace(pa.layer, layers.size());
      if (added) {
        layers.push_back(pa.layer);
      }
      steps_put(body, c);
      steps_put(body, it->second);
      steps_put(body, static_cast<uint64_t>(pa.x));
      steps_put(body, static_cast<uint64_t>(pa.y));
    }
  }
  std::string out;
  steps_put(out, layers.size());
  for (const auto& l : layers) {
    steps_put(out, l.size());
    out += l;
  }
  std::ofstream(file, std::ios::binary) << out << body;
  return {};
}
std::vector<livehd::routing::Net_access> steps_read_access(const fs::path& file, const livehd::physical::Floorplan& fp) {
  const auto text = livehd::file_utils::read_file(file.string()).value_or("");
  std::string_view in(text);
  std::vector<std::string> layers(steps_get(in));
  for (auto& l : layers) {
    l = steps_get_text(in, file);
  }
  std::vector<livehd::routing::Net_access> out(steps_get(in));
  for (auto& na : out) {
    const auto& net = fp.nets.at(steps_get(in));
    na.net = net.name.str();
    na.pins.resize(steps_get(in));
    for (auto& pa : na.pins) {
      pa.pin = livehd::physical::connection_label(net.connections.at(steps_get(in)));
      pa.layer = layers.at(steps_get(in));
      pa.x = static_cast<int64_t>(steps_get(in));
      pa.y = static_cast<int64_t>(steps_get(in));
    }
  }
  return out;
}
// clock_drivers.bin: the clock net driver pins (Options::clock_net_drivers) as frame (net, connection) pairs.
std::string steps_write_clock_drivers(const fs::path& file, const livehd::placement::Clock_driver_pins& drivers, const livehd::physical::Floorplan& fp) {
  const Steps_frame_pins pins(fp);
  std::string out;
  steps_put(out, drivers.size());
  for (const auto& [inst, pin] : drivers) {
    const auto at = pins.pin.find(livehd::physical::connection_label(inst.str(), pin.str()));
    if (at == pins.pin.end()) {
      return "clock driver " + inst.str() + "/" + pin.str() + " is not in the frame";
    }
    const auto& c = fp.nets[at->second.first].connections[at->second.second];
    if (c.instance != inst || c.pin != pin) {
      return "clock driver " + inst.str() + "/" + pin.str() + " has an ambiguous label";
    }
    steps_put(out, at->second.first);
    steps_put(out, at->second.second);
  }
  std::ofstream(file, std::ios::binary) << out;
  return {};
}
livehd::placement::Clock_driver_pins steps_read_clock_drivers(const fs::path& file, const livehd::physical::Floorplan& fp) {
  const auto text = livehd::file_utils::read_file(file.string()).value_or("");
  std::string_view in(text);
  livehd::placement::Clock_driver_pins out;
  for (auto n = steps_get(in); n > 0; --n) {
    const auto net = steps_get(in);
    const auto& c = fp.nets.at(net).connections.at(steps_get(in));
    out.emplace(c.instance, c.pin);
  }
  return out;
}
// pin_locations.bin: the placement's pin positions when they do not follow from the frame and the LEF (the final
// legalization keeps its RC geometry's): per frame (net, connection) that has one, its x and y (doubles, bit exact).
// Then, by label, the pins that lost their net after the measurement (a flop output whose last reader went away).
void steps_write_pin_locations(const fs::path& file, const livehd::physical::Pin_locations& pins, const livehd::physical::Floorplan& fp) {
  std::string body;
  uint64_t count = 0;
  std::unordered_set<const livehd::Pin_label*> found;
  const auto put = [&](const std::pair<double, double>& xy) {
    steps_put(body, std::bit_cast<uint64_t>(xy.first));
    steps_put(body, std::bit_cast<uint64_t>(xy.second));
  };
  for (uint64_t n = 0; n < fp.nets.size(); ++n) {
    for (uint64_t c = 0; c < fp.nets[n].connections.size(); ++c) {
      const auto& conn = fp.nets[n].connections[c];
      const auto at = pins.find(livehd::Pin_label(conn.instance, conn.pin));
      if (at == pins.end()) {
        continue;
      }
      found.insert(&at->first);
      steps_put(body, n);
      steps_put(body, c);
      put(at->second);
      ++count;
    }
  }
  for (const auto& [label, xy] : pins) {
    if (!found.contains(&label)) {
      const auto text = label.str();
      steps_put(body, text.size());
      body += text;
      put(xy);
    }
  }
  std::string out;
  steps_put(out, count);
  std::ofstream(file, std::ios::binary) << out << body;
}
livehd::physical::Pin_locations steps_read_pin_locations(const fs::path& file, const livehd::physical::Floorplan& fp) {
  const auto text = livehd::file_utils::read_file(file.string()).value_or("");
  std::string_view in(text);
  livehd::physical::Pin_locations out;
  const auto get = [&] {
    const auto x = std::bit_cast<double>(steps_get(in));
    return std::pair{x, std::bit_cast<double>(steps_get(in))};
  };
  for (auto n = steps_get(in); n > 0; --n) {
    const auto net = steps_get(in);
    const auto& c = fp.nets.at(net).connections.at(steps_get(in));
    out.emplace(livehd::Pin_label(c.instance, c.pin), get());
  }
  while (!in.empty()) {
    const auto label = steps_get_text(in, file);
    out.emplace(livehd::Pin_label(label), get());
  }
  return out;
}
// verify.tsv: the router's verify findings, the baseline post_size and hold repair compare their own runs with.
void steps_write_verify(const fs::path& file, const std::vector<livehd::routing::Verify_finding>& findings) {
  std::ofstream out(file);
  for (const auto& f : findings) {
    out << f.kind << '\t' << f.layer << '\t' << f.nets << '\t' << f.xl << '\t' << f.yl << '\t' << f.xh << '\t' << f.yh << '\n';
  }
}
std::vector<livehd::routing::Verify_finding> steps_read_verify(const fs::path& file) {
  std::vector<livehd::routing::Verify_finding> out;
  std::ifstream in(file);
  std::string line;
  while (std::getline(in, line)) {
    std::vector<std::string> f = absl::StrSplit(line, '\t');
    if (f.size() != 7) {
      throw Lhd_error{"checkpoint", "malformed verify finding in the entry", file.string()};
    }
    out.push_back({f[0], f[1], f[2], std::stoll(f[3]), std::stoll(f[4]), std::stoll(f[5]), std::stoll(f[6])});
  }
  return out;
}
}  // namespace lhd
