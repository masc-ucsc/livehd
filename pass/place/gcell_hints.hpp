// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// What the global router (legroute.global) hands the detailed router (todo/livehd/3p-pnrflow.html, B4): its grid, the
// gcell of every cell, the gcells every net's global route crosses, and the use of every gcell against its capacity.
// Route-first is bound to them; what it cannot do inside them is reported per gcell for the next global-route round.
#pragma once
#include <algorithm>
#include <cstdint>
#include <istream>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace livehd::gcell {
struct Hints {
  // DEF DBU; gcell index = row * cols + col
  int64_t            x0 = 0, y0 = 0, tile_w = 0, tile_h = 0;
  int                cols = 0, rows = 0;
  std::vector<float> util_h, util_v;  // per gcell: the busiest edge touching it, demand over the admitted capacity
  // Per gcell: of the global-route edges at it, the share that belong to trees the maze had to make. The global
  // router tries a net's Steiner tree as straight, L and then Z routes and goes to the maze only when none fits (a
  // net of more than 32 gcells always uses the maze and is not counted), so a high share marks a gcell where routes
  // already had to go round, whatever its use says.
  std::vector<float> maze_share;
  enum Kind : uint8_t {
    routed     = 0,  // the global route crosses `gcells`
    single     = 1,  // every pin in one gcell: no edge was needed
    unresolved = 2   // the global router found no tree: not binding
  };
  struct Net {
    std::vector<int> gcells;  // sorted, unique
    std::vector<int> edges;   // the global route's tree: pairs of adjacent gcells (2 entries per edge)
    // The Steiner tree the global route followed, made on the net's pins: the one tree both routers use. Empty when
    // the route is a maze tree (a net of many gcells, or one that did not fit its tree): then the gcells are the guide.
    struct Pin {
      int         comp = -1;  // floorplan component index; -1: a terminal
      std::string name;       // the pin's name on the component's master, or the terminal's name
      int         vertex = -1;
    };
    std::vector<int64_t> tree_xy;     // per vertex: x, y (DEF DBU)
    std::vector<int>     tree_edges;  // 2 vertex indices per edge
    std::vector<Pin>     tree_pins;
    // A layered global route (todo/livehd/3p-pnrflow.html 2.1): per edge of `edges`, the index into Hints::layers of
    // the layer the global router assigned it (-1: none). Empty without a layered route. The band is what the detailed
    // router may prefer (route.gcell_bands): the two lowest layers carry short hops and local wiring, the rest trunks.
    std::vector<int8_t> edge_layers;
    // Panel track assignment (todo/livehd/3p-pnrflow.html, stage 2; place.legroute.panel): each straight run of the
    // tree across gcell borders, one per row (horizontal) or column (vertical) and maximal, got one track of one layer
    // for its whole length by interval packing in its panel. layer: index into Hints::panel_layers; band: the gcell row
    // (horizontal) or column; lo..hi: the gcells along the band it spans (it crosses the borders between them);
    // coord: the track's coordinate (DEF DBU, y for a horizontal layer); over: no free track fit, the run shares one.
    struct Panel_run {
      int8_t  layer      = -1;
      bool    horizontal = true;
      bool    over       = false;
      int     band = 0, lo = 0, hi = 0;
      int64_t coord = 0;
    };
    std::vector<Panel_run> panel;
    uint8_t          kind     = routed;
    bool             no_pattern = false;  // no straight, L or Z route of its tree fit: the maze made the tree
    float            pressure = 1;  // above 1: the tree crosses an edge over its limit
    uint32_t         pins     = 0;
  };
  std::vector<std::string>             layers;  // the global router's layers, bottom-up (a layered route only)
  std::vector<std::string>             panel_layers;  // the layers of Net::panel, bottom-up (a panel assignment only)
  std::unordered_map<std::string, Net> nets;   // by net name
  std::unordered_map<std::string, int> cells;  // component name -> gcell of its centre
  bool empty() const { return cols <= 0 || rows <= 0 || tile_w <= 0 || tile_h <= 0; }
  int  gcell_of(int64_t x, int64_t y) const {
    const int c = std::clamp(int((x - x0) / tile_w), 0, cols - 1), r = std::clamp(int((y - y0) / tile_h), 0, rows - 1);
    return r * cols + c;
  }
};

inline void write_hints(const Hints& h, std::ostream& out) {
  out << "grid " << h.x0 << ' ' << h.y0 << ' ' << h.tile_w << ' ' << h.tile_h << ' ' << h.cols << ' ' << h.rows << '\n';
  for (const auto* v : {&h.util_h, &h.util_v, &h.maze_share}) {
    out << (v == &h.util_h ? "util_h" : v == &h.util_v ? "util_v" : "maze_share");
    for (float u : *v) {
      out << ' ' << u;
    }
    out << '\n';
  }
  if (!h.layers.empty()) {  // written only for a layered route: other hints files stay as they were
    out << "layers";
    for (const auto& l : h.layers) {
      out << ' ' << l;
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
    if (!n.edge_layers.empty()) {
      out << ' ' << n.edge_layers.size();
      for (const auto l : n.edge_layers) {
        out << ' ' << int(l);
      }
    }
    out << '\n';
  }
  for (const auto& [name, g] : h.cells) {
    out << "cell " << name << ' ' << g << '\n';
  }
  if (!h.panel_layers.empty()) {  // a panel assignment only: other hints files stay as they were
    out << "panel_layers";
    for (const auto& l : h.panel_layers) {
      out << ' ' << l;
    }
    out << '\n';
    for (const auto& [name, n] : h.nets) {
      if (n.panel.empty()) {
        continue;
      }
      out << "panel " << name << ' ' << n.panel.size();
      for (const auto& r : n.panel) {
        out << ' ' << int(r.layer) << ' ' << int(r.horizontal) << ' ' << int(r.over) << ' ' << r.band << ' ' << r.lo << ' ' << r.hi
            << ' ' << r.coord;
      }
      out << '\n';
    }
  }
}

inline Hints read_hints(std::istream& in) {
  Hints       h;
  std::string line, key;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    if (!(ls >> key)) {
      continue;
    }
    if (key == "grid") {
      ls >> h.x0 >> h.y0 >> h.tile_w >> h.tile_h >> h.cols >> h.rows;
    } else if (key == "util_h" || key == "util_v" || key == "maze_share") {
      auto& v = key == "util_h" ? h.util_h : key == "util_v" ? h.util_v : h.maze_share;
      for (float u; ls >> u;) {
        v.push_back(u);
      }
    } else if (key == "net") {
      std::string name;
      int         kind = 0;
      size_t      count = 0;
      Hints::Net  n;
      ls >> name >> kind >> n.pressure >> n.pins >> count;
      n.kind       = uint8_t(kind & 3);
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
          if (size_t nl = 0; ls >> nl) {  // the layers of a layered route
            n.edge_layers.resize(nl);
            for (auto& l : n.edge_layers) {
              int v = -1;
              ls >> v;
              l = int8_t(v);
            }
          } else {
            ls.clear();
          }
        } else {
          ls.clear();  // a file without the Steiner trees
        }
      } else {
        ls.clear();  // a file without the tree edges
      }
      h.nets.emplace(std::move(name), std::move(n));
    } else if (key == "layers") {
      for (std::string l; ls >> l;) {
        h.layers.push_back(std::move(l));
      }
    } else if (key == "panel_layers") {
      for (std::string l; ls >> l;) {
        h.panel_layers.push_back(std::move(l));
      }
    } else if (key == "panel") {  // written after the net lines
      std::string name;
      size_t      count = 0;
      ls >> name >> count;
      std::vector<Hints::Net::Panel_run> runs(count);
      for (auto& r : runs) {
        int layer = -1, horizontal = 1, over = 0;
        ls >> layer >> horizontal >> over >> r.band >> r.lo >> r.hi >> r.coord;
        r.layer      = int8_t(layer);
        r.horizontal = horizontal != 0;
        r.over       = over != 0;
      }
      if (const auto it = h.nets.find(name); it != h.nets.end()) {
        it->second.panel = std::move(runs);
      }
    } else if (key == "cell") {
      std::string name;
      int         g = 0;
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
