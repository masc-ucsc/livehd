// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// What the global router (legroute.global) hands the detailed router: its grid, the
// gcell of every cell, the gcells every net's global route crosses, and the use of every gcell against its capacity.
// Route-first is bound to them; what it cannot do inside them is reported per gcell for the next global-route round.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <istream>
#include <map>
#include <ostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "gcell_buffer_tree.hpp"
#include "macro_halo.hpp"

namespace livehd::gcell {
struct Buffer_assignment {
  std::string master;
  std::vector<std::string> sinks, instances, masters;
  Buffer_topology topology;
  // The singles are retained as a complete rollback plan. Each measured alternative consumes
  // one input and keeps both branches, with the first branch providing the shared site.
  struct Fork {
    size_t first, second;
    std::string master, input, output0, output1;
    bool operator==(const Fork&) const = default;
  };
  std::vector<Fork> forks;
  // Transient electrical view of this plan. Loads are in branch order,
  // followed by the source. A wire goes to each branch, then each sink.
  struct Segments {
    std::vector<float> load_ff, wire_ps;
    std::vector<uint32_t> parent;
  };
  Segments segments;
};
using Buffer_assignments = std::map<std::string, Buffer_assignment>;
// The names of the planned repeaters start with this, as virtual cells of a plan and later as placed cells.
inline constexpr std::string_view kRepeater_prefix = "__gr_buffer_";
// Two of them that share one cell with two outputs start with this instead (paired_forks.cpp).
inline constexpr std::string_view kFork_prefix = "__gr_fork_";
// The cells that later steps put into a finished placement: those of the clock and reset trees, and the planned repeaters. They stand where
// their wire passes, also in the margin of a macro, which only keeps the other cells out.
inline bool placed_late(std::string_view instance) {
  const auto dot = instance.rfind('.');
  const auto leaf = dot == std::string_view::npos ? instance : instance.substr(dot + 1);
  return leaf.starts_with("__pcrs_") || leaf.starts_with(kRepeater_prefix) || leaf.starts_with(kFork_prefix);
}
// The net behind a planned repeater.
inline std::string stage_net(const std::string& repeater) { return repeater + "_net"; }
struct Realization_history {
  std::array<int64_t, 6> grid{};
  std::map<std::string, unsigned> buffers;
  std::map<std::string, std::pair<double, double>> flop_targets;
  std::map<int, int> cuts;
};
struct Hints {
  std::set<std::string> reset_nets;
  Buffer_assignments buffers;  // original driver pin -> branches on its global tree
  // DEF DBU; gcell index = row * cols + col
  int64_t x0 = 0, y0 = 0, tile_w = 0, tile_h = 0;
  int cols = 0, rows = 0;
  bool open_margins = false;          // planned with the macro margins as ordinary room (Legroute_options::open_margins)
  std::vector<int> site_capacity;     // GR supply after fixed obstacles and placement reserves
  std::vector<int> dr_site_capacity;  // optional physical supply after releasing the reserves for signal DR
  std::vector<int> edge_capacity;     // interleaved east/north edge limits of the real-capacity plan, when requested
  std::vector<float> util_h, util_v;  // per gcell: the busiest edge touching it, demand over the admitted capacity
  // Temporary demand for one placement update before clock siting. Includes
  // virtual stages. This is not a reduction in the router's physical supply.
  struct Placement_load {
    double sites = 0, pins_left = 0;
  };
  std::vector<Placement_load> placement_load;
  int64_t site_pitch = 0, row_height = 0;
  // Per gcell: of the global-route edges at it, the share that belong to trees the maze had to make. The global
  // router tries a net's Steiner tree as straight, L and then Z routes and goes to the maze only when none fits (a
  // net of more than 32 gcells always uses the maze and is not counted), so a high share marks a gcell where routes
  // already had to go round, whatever its use says.
  std::vector<float> maze_share;
  enum Kind : uint8_t {
    routed = 0,     // the global route crosses `gcells`
    single = 1,     // every pin in one gcell: no edge was needed
    unresolved = 2  // the global router found no tree: not binding
  };
  struct Net {
    std::vector<int> access_tiles;  // pin order for repairing the selected route
    std::vector<int> gcells;  // sorted, unique
    std::vector<int> edges;   // the global route's tree: pairs of adjacent gcells (2 entries per edge)
    // The Steiner tree the global route followed, made on the net's pins: the one tree both routers use. Empty when
    // the route is a maze tree (a net of many gcells, or one that did not fit its tree): then the gcells are the guide.
    struct Pin {
      int comp = -1;     // floorplan component index; -1: a terminal
      std::string name;  // the pin's name on the component's master, or the terminal's name
      int vertex = -1;
    };
    std::vector<int64_t> tree_xy;  // per vertex: x, y (DEF DBU)
    std::vector<int> tree_edges;   // 2 vertex indices per edge
    std::vector<Pin> tree_pins;
    uint8_t kind = routed;
    bool no_pattern = false;  // no straight, L or Z route of its tree fit: the maze made the tree
    float pressure = 1;       // above 1: the tree crosses an edge over its limit
    uint32_t pins = 0;
  };
  std::unordered_map<std::string, Net> nets;   // by net name
  std::unordered_map<std::string, int> cells;  // component name -> gcell of its centre
  bool empty() const { return cols <= 0 || rows <= 0 || tile_w <= 0 || tile_h <= 0; }
  int gcell_of(int64_t x, int64_t y) const {
    const int c = std::clamp(int((x - x0) / tile_w), 0, cols - 1), r = std::clamp(int((y - y0) / tile_h), 0, rows - 1);
    return r * cols + c;
  }
};

inline void write_hints(const Hints& h, std::ostream& out) {
  out << "grid " << h.x0 << ' ' << h.y0 << ' ' << h.tile_w << ' ' << h.tile_h << ' ' << h.cols << ' ' << h.rows << '\n';
  if (h.open_margins) {
    out << "open_margins\n";
  }
  const auto sites = [&](const char* key, const std::vector<int>& capacity) {
    if (!capacity.empty()) {
      out << key;
      for (int v : capacity) {
        out << ' ' << v;
      }
      out << '\n';
    }
  };
  sites("site_capacity", h.site_capacity);
  sites("dr_site_capacity", h.dr_site_capacity);
  if (!h.edge_capacity.empty()) {
    out << "edge_capacity";
    for (int value : h.edge_capacity) {
      out << ' ' << value;
    }
    out << '\n';
  }
  for (const auto* v : {&h.util_h, &h.util_v, &h.maze_share}) {
    out << (v == &h.util_h ? "util_h" : v == &h.util_v ? "util_v" : "maze_share");
    for (float u : *v) {
      out << ' ' << u;
    }
    out << '\n';
  }
  for (const auto& [name, n] : h.nets) {
    out << "net " << name << ' ' << (int(n.kind) + (n.no_pattern ? 4 : 0)) << ' ' << n.pressure << ' ' << n.pins << ' ' << n.gcells.size();
    for (int g : n.gcells) {
      out << ' ' << g;
    }
    out << ' ' << n.edges.size();
    for (int g : n.edges) {
      out << ' ' << g;
    }
    out << ' ' << n.tree_xy.size();
    for (int64_t v : n.tree_xy) {
      out << ' ' << v;
    }
    out << ' ' << n.tree_edges.size();
    for (int v : n.tree_edges) {
      out << ' ' << v;
    }
    out << ' ' << n.tree_pins.size();
    for (const auto& p : n.tree_pins) {
      out << ' ' << p.comp << ' ' << p.name << ' ' << p.vertex;
    }
    for (int tile : n.access_tiles) {
      out << ' ' << tile;
    }
    out << '\n';
  }
  for (const auto& net : h.reset_nets) {
    out << "reset " << net << '\n';
  }
  for (const auto& [driver, plan] : h.buffers) {
    out << "buffers " << driver << ' ' << plan.master << ' ' << plan.sinks.size();
    for (const auto& sink : plan.sinks) {
      out << ' ' << sink;
    }
    out << ' ' << plan.topology.branches.size();
    const auto loads = [&](const auto& v) {
      out << ' ' << v.size();
      for (int i : v) {
        out << ' ' << i;
      }
    };
    size_t index = 0;
    for (const auto& branch : plan.topology.branches) {
      out << ' ' << plan.instances.at(index++);
      out << ' ' << branch.tile;
      loads(branch.loads);
    }
    loads(plan.topology.root);
    if (!plan.masters.empty()) {
      out << " masters";
      for (const auto& name : plan.masters) {
        out << ' ' << name;
      }
    }
    out << '\n';
  }
  for (const auto& [driver, plan] : h.buffers) {
    for (const auto& f : plan.forks) {
      out << "fork " << driver << ' ' << f.first << ' ' << f.second << ' ' << f.master << ' ' << f.input << ' ' << f.output0 << ' ' << f.output1 << '\n';
    }
  }
  for (const auto& [name, g] : h.cells) {
    out << "cell " << name << ' ' << g << '\n';
  }
}

inline Hints read_hints(std::istream& in) {
  Hints h;
  std::string line, key;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    if (!(ls >> key)) {
      continue;
    }
    if (key == "grid") {
      ls >> h.x0 >> h.y0 >> h.tile_w >> h.tile_h >> h.cols >> h.rows;
    } else if (key == "reset") {
      std::string net;
      if (!(ls >> net)) {
        throw std::runtime_error("missing reset net name");
      }
      h.reset_nets.insert(std::move(net));
    } else if (key == "fork") {
      std::string driver;
      Buffer_assignment::Fork f;
      if (!(ls >> driver >> f.first >> f.second >> f.master >> f.input >> f.output0 >> f.output1) || !h.buffers.contains(driver)) {
        throw std::runtime_error("invalid global fork");
      }
      auto& plan = h.buffers.at(driver);
      if (f.first >= plan.instances.size() || f.second >= plan.instances.size() || f.first == f.second || f.output0 == f.output1
          || std::ranges::any_of(plan.forks, [&](const auto& prior) {
               return f.first == prior.first || f.first == prior.second || f.second == prior.first || f.second == prior.second;
             })) {
        throw std::runtime_error("invalid global fork branches");
      }
      plan.forks.push_back(std::move(f));
    } else if (key == "buffers") {
      std::string driver;
      Buffer_assignment plan;
      size_t n;
      const auto count = [&]() {
        if (!(ls >> n) || n > line.size()) {
          throw std::runtime_error("invalid global buffer plan count");
        }
        return n;
      };
      ls >> driver >> plan.master;
      plan.sinks.resize(count());
      for (auto& sink : plan.sinks) {
        ls >> sink;
      }
      plan.topology.branches.resize(count());
      size_t available = 0;
      const auto loads = [&](auto& v) {
        v.resize(count());
        for (int& i : v) {
          if (!(ls >> i) || i < -int64_t(available) || i >= int64_t(plan.sinks.size())) {
            throw std::runtime_error("invalid global buffer load");
          }
        }
      };
      plan.instances.resize(plan.topology.branches.size());
      for (auto& branch : plan.topology.branches) {
        ls >> plan.instances[available];
        if (!(ls >> branch.tile) || branch.tile < 0 || branch.tile >= int64_t(h.cols) * h.rows) {
          throw std::runtime_error("invalid buffer gcell");
        }
        loads(branch.loads);
        ++available;
      }
      loads(plan.topology.root);
      if (std::string tag; ls >> tag) {
        if (tag != "masters") {
          throw std::runtime_error("unexpected global buffer plan field");
        }
        for (std::string master; ls >> master;) {
          plan.masters.push_back(std::move(master));
        }
        if (plan.masters.size() != plan.instances.size()) {
          throw std::runtime_error("global buffer master count differs from instance count");
        }
      }
      if (!h.buffers.emplace(driver, std::move(plan)).second) {
        throw std::runtime_error("duplicate global buffer plan");
      }
    } else if (key == "open_margins") {
      h.open_margins = true;
    } else if (key == "site_capacity" || key == "dr_site_capacity") {
      auto& capacity = key == "site_capacity" ? h.site_capacity : h.dr_site_capacity;
      for (int v; ls >> v;) {
        capacity.push_back(v);
      }
    } else if (key == "edge_capacity") {
      for (int value; ls >> value;) {
        h.edge_capacity.push_back(value);
      }
    } else if (key == "util_h" || key == "util_v" || key == "maze_share") {
      auto& v = key == "util_h" ? h.util_h : key == "util_v" ? h.util_v : h.maze_share;
      for (float u; ls >> u;) {
        v.push_back(u);
      }
    } else if (key == "net") {
      std::string name;
      int kind = 0;
      size_t count = 0;
      Hints::Net n;
      ls >> name >> kind >> n.pressure >> n.pins >> count;
      n.kind = uint8_t(kind & 3);
      n.no_pattern = (kind & 4) != 0;
      n.gcells.resize(count);
      for (auto& g : n.gcells) {
        ls >> g;
      }
      if (size_t m = 0; ls >> m) {
        n.edges.resize(m);
        for (auto& g : n.edges) {
          ls >> g;
        }
        size_t nx = 0, ne = 0, np = 0;
        if (ls >> nx) {
          n.tree_xy.resize(nx);
          for (auto& v : n.tree_xy) {
            ls >> v;
          }
          ls >> ne;
          n.tree_edges.resize(ne);
          for (auto& v : n.tree_edges) {
            ls >> v;
          }
          ls >> np;
          n.tree_pins.resize(np);
          for (auto& p : n.tree_pins) {
            ls >> p.comp >> p.name >> p.vertex;
          }
          // Older handoffs end at the Steiner pins. Capacity replay also needs the pin tiles in order.
          for (int tile; ls >> tile;) {
            if (tile < 0 || tile >= int64_t(h.rows) * h.cols) {
              throw std::runtime_error("invalid global access tile");
            }
            n.access_tiles.push_back(tile);
          }
        } else {
          ls.clear();  // a file without the Steiner trees
        }
      } else {
        ls.clear();  // a file without the tree edges
      }
      h.nets.emplace(std::move(name), std::move(n));
    } else if (key == "cell") {
      std::string name;
      int g = 0;
      ls >> name >> g;
      h.cells.emplace(std::move(name), g);
    }
    if (ls.fail() && !ls.eof()) {
      throw std::runtime_error("malformed gcell hints line: " + line);
    }
  }
  if (h.empty()) {
    throw std::runtime_error("gcell hints without a grid");
  }
  return h;
}
}  // namespace livehd::gcell
