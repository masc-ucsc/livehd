// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Panel track assignment (todo/livehd/3p-pnrflow.html, stage 2; Legroute_options::panel_assign). The global route's
// tree edges are cut into straight runs, one per gcell row (horizontal) or column (vertical) and maximal; every run
// gets one track of one layer of its direction for its whole length. A panel is one band of gcells (a row for the
// horizontal layers, a column for the vertical ones); along it a run occupies units: the borders it crosses and the
// gcells between them (with panel_inclusive also its two end gcells). Each panel is packed alone by the left-edge
// algorithm: runs by their first unit, each on the free track whose last run ends latest before it starts (best fit),
// trying the layers in a fixed order (short runs bottom-up, the escape layer only for runs of at most panel_low_hops
// gcells; long runs top-down); a track must be free of the grid's obstacles (power, macros) over the run, and a layer
// may not hold more runs at a unit than its capacity there (the residual of the layered model, or the raw tracks).
// A run no track takes is left on the track it overlaps least and counted: that is what the panels cannot hold.
// Deterministic; the per-border crossings against the free tracks are the density bound no assignment beats.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <limits>
#include <numeric>
#include <string>

#include "legroute_internal.hpp"

namespace livehd::placement::lr {
namespace {
struct Run {
  int net = 0, c0 = 0, c1 = 0;  // gcells along the band
  int s = 0, e = 0;             // units occupied (inclusive)
};
}  // namespace

void panel_assign(const Design& d, const Grid& g, const std::vector<std::vector<int>>& cap,
                  const std::vector<const std::vector<std::pair<int, int>>*>& trees, Legroute_plan_report::Panel& out,
                  std::vector<std::vector<gcell::Hints::Net::Panel_run>>* runs_out) {
  const auto   start = Clock::now();
  const auto&  opt   = d.opt;
  const size_t NL    = g.layers.size();
  out                = {};
  out.ran            = true;
  for (const auto& l : g.layers) {
    out.layers.push_back({l.name, l.horizontal, 0, 0, 0, 0});
  }
  if (runs_out) {
    runs_out->assign(trees.size(), {});
  }
  const bool     escape    = NL > 0 && !g.escape_layer.empty() && g.layers[0].name == g.escape_layer;
  const unsigned low_hops  = std::max(1u, opt.panel_low_hops);
  const bool     inclusive = opt.panel_inclusive;
  std::ofstream  tsv;
  if (!opt.panel_report.empty()) {
    tsv.open(opt.panel_report);
    tsv << "dir\tband\truns\tunassigned\tunassigned_gcells\tcrossings\tsupply\texcess\tworst_border_excess";
    for (const auto& l : g.layers) {
      tsv << '\t' << l.name << "_cross\t" << l.name << "_supply";
    }
    tsv << '\n';
  }
  for (const bool horizontal : {true, false}) {
    const int n  = horizontal ? g.cols : g.rows;  // gcells along a band
    const int nb = horizontal ? g.rows : g.cols;  // bands
    const int U  = 2 * n - 1;                     // units: 2c the gcell, 2c+1 the border to the next
    if (n <= 0 || nb <= 0) {
      continue;
    }
    std::vector<int> dl;  // the layers of this direction, bottom-up
    for (size_t l = 0; l < NL; ++l) {
      if (g.layers[l].horizontal == horizontal) {
        dl.push_back(int(l));
      }
    }
    if (dl.empty()) {
      continue;
    }
    // the runs per band
    std::vector<std::vector<Run>> band_runs(static_cast<size_t>(nb));
    for (size_t ni = 0; ni < trees.size(); ++ni) {
      if (!trees[ni]) {
        continue;
      }
      std::vector<std::pair<int, int>> steps;  // band, gcell along it of the edge's lower end
      for (const auto& [a, b] : *trees[ni]) {
        const bool h = g.row(a) == g.row(b);
        if (h != horizontal) {
          continue;
        }
        const int lo = std::min(a, b);
        steps.emplace_back(horizontal ? g.row(lo) : g.col(lo), horizontal ? g.col(lo) : g.row(lo));
      }
      std::sort(steps.begin(), steps.end());
      steps.erase(std::unique(steps.begin(), steps.end()), steps.end());
      for (size_t i = 0; i < steps.size();) {
        size_t j = i + 1;
        while (j < steps.size() && steps[j].first == steps[i].first && steps[j].second == steps[j - 1].second + 1) {
          ++j;
        }
        Run r;
        r.net = int(ni);
        r.c0  = steps[i].second;
        r.c1  = steps[j - 1].second + 1;
        r.s   = inclusive ? 2 * r.c0 : 2 * r.c0 + 1;
        r.e   = inclusive ? 2 * r.c1 : 2 * r.c1 - 1;
        band_runs[size_t(steps[i].first)].push_back(r);
        i = j;
      }
    }
    // the obstacles per layer, bucketed by band
    std::vector<std::vector<std::vector<const physical::Rect*>>> obst(NL);
    for (const int l : dl) {
      const auto& L = g.layers[size_t(l)];
      obst[size_t(l)].assign(size_t(nb), {});
      for (const auto& r : g.obstacles[size_t(l)]) {
        const double lo = (horizontal ? r.yl : r.xl) - double(L.pitch) / 2, hi = (horizontal ? r.yh : r.xh) + double(L.pitch) / 2;
        const int    b0 = horizontal ? g.row_of(lo) : g.col_of(lo), b1 = horizontal ? g.row_of(hi) : g.col_of(hi);
        for (int b = b0; b <= b1; ++b) {
          obst[size_t(l)][size_t(b)].push_back(&r);
        }
      }
    }
    const double gcell_um = double(horizontal ? g.tile_w : g.tile_h) / double(g.dbu);
    for (int band = 0; band < nb; ++band) {
      const auto t0   = Clock::now();
      auto&      runs = band_runs[size_t(band)];
      std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) {
        return a.s != b.s ? a.s < b.s : a.e != b.e ? a.e > b.e : a.net < b.net;
      });
      struct Panel_layer {
        int64_t               first = 0;
        int                   T     = 0;
        std::vector<int>      blocked_prefix;  // per track: U + 1 prefix counts of blocked units
        std::vector<int>      capu, used, last_end;
        std::vector<uint16_t> occ;  // per track and unit: runs on it (an over run shares)
      };
      std::vector<Panel_layer> pl(dl.size());
      for (size_t i = 0; i < dl.size(); ++i) {
        const int   l     = dl[i];
        const auto& L     = g.layers[size_t(l)];
        auto&       P     = pl[i];
        const auto [a, b] = g.tracks(l, band);
        P.first           = a;
        P.T               = int(std::max<int64_t>(0, b - a + 1));
        std::vector<char> blocked(size_t(P.T) * size_t(U), 0);
        for (const auto* r : obst[size_t(l)][size_t(band)]) {
          const double lo = (horizontal ? r->yl : r->xl) - double(L.pitch) / 2,
                       hi = (horizontal ? r->yh : r->xh) + double(L.pitch) / 2;
          const double al = horizontal ? r->xl : r->yl, ah = horizontal ? r->xh : r->yh;
          for (int k = 0; k < P.T; ++k) {
            const auto x = double(g.track_coord(l, a + k));
            if (x <= lo || x >= hi) {
              continue;
            }
            for (int c = 0; c < n; ++c) {
              const double c_lo = double(horizontal ? g.left(c) : g.bottom(c)),
                           c_hi = c_lo + double(horizontal ? g.tile_w : g.tile_h);
              if (ah > c_lo && al < c_hi) {
                blocked[size_t(k) * size_t(U) + size_t(2 * c)] = 1;
              }
              if (c + 1 < n && al <= c_hi && ah >= c_hi) {
                blocked[size_t(k) * size_t(U) + size_t(2 * c + 1)] = 1;
              }
            }
          }
        }
        P.blocked_prefix.assign(size_t(P.T) * size_t(U + 1), 0);
        for (int k = 0; k < P.T; ++k) {
          for (int u = 0; u < U; ++u) {
            P.blocked_prefix[size_t(k) * size_t(U + 1) + size_t(u + 1)]
                = P.blocked_prefix[size_t(k) * size_t(U + 1) + size_t(u)] + blocked[size_t(k) * size_t(U) + size_t(u)];
          }
        }
        P.capu.assign(size_t(U), 0);
        const auto tile_cap = [&](int c) { return cap[size_t(l)][size_t(horizontal ? g.tile(c, band) : g.tile(band, c))]; };
        for (int c = 0; c < n; ++c) {
          P.capu[size_t(2 * c)] = tile_cap(c);
          if (c + 1 < n) {
            P.capu[size_t(2 * c + 1)] = std::min(tile_cap(c), tile_cap(c + 1));
          }
        }
        P.used.assign(size_t(U), 0);
        P.last_end.assign(size_t(P.T), -1);
        P.occ.assign(size_t(P.T) * size_t(U), 0);
      }
      const auto free_over = [&](const Panel_layer& P, int k, int s, int e) {
        return P.blocked_prefix[size_t(k) * size_t(U + 1) + size_t(e + 1)] - P.blocked_prefix[size_t(k) * size_t(U + 1) + size_t(s)]
               == 0;
      };
      size_t band_unassigned        = 0;
      double band_unassigned_gcells = 0;
      for (const auto& r : runs) {
        const int           len    = r.c1 - r.c0;
        const bool          is_low = len <= int(low_hops);
        std::vector<size_t> order;  // indices into dl
        if (is_low) {
          for (size_t i = 0; i < dl.size(); ++i) {
            order.push_back(i);
          }
        } else {
          for (size_t i = dl.size(); i-- > 0;) {
            if (!(escape && dl[i] == 0)) {
              order.push_back(i);
            }
          }
        }
        int pick_layer = -1, pick_track = -1;
        for (const size_t i : order) {
          auto& P  = pl[i];
          bool  ok = true;
          for (int u = r.s; u <= r.e && ok; ++u) {
            ok = P.used[size_t(u)] < P.capu[size_t(u)];
          }
          if (!ok) {
            continue;
          }
          int best = -1;
          for (int k = 0; k < P.T; ++k) {
            if (P.last_end[size_t(k)] < r.s && (best < 0 || P.last_end[size_t(k)] > P.last_end[size_t(best)])
                && free_over(P, k, r.s, r.e)) {
              best = k;
            }
          }
          if (best >= 0) {
            pick_layer = int(i);
            pick_track = best;
            break;
          }
        }
        bool over = false;
        if (pick_layer < 0) {  // no free track: the one it overlaps least (other runs, obstacles, the layer's limit)
          over          = true;
          int64_t worst = std::numeric_limits<int64_t>::max();
          for (const size_t i : order) {
            const auto& P    = pl[i];
            int         full = 0;
            for (int u = r.s; u <= r.e; ++u) {
              full += P.used[size_t(u)] >= P.capu[size_t(u)];
            }
            for (int k = 0; k < P.T; ++k) {
              int64_t cost = full;
              for (int u = r.s; u <= r.e; ++u) {
                cost += P.occ[size_t(k) * size_t(U) + size_t(u)] > 0;
              }
              cost += 2
                      * (P.blocked_prefix[size_t(k) * size_t(U + 1) + size_t(r.e + 1)]
                         - P.blocked_prefix[size_t(k) * size_t(U + 1) + size_t(r.s)]);
              if (cost < worst) {
                worst      = cost;
                pick_layer = int(i);
                pick_track = k;
              }
            }
          }
        }
        out.runs      += 1;
        out.run_um    += len * gcell_um;
        out.long_runs += !is_low;
        if (over) {
          out.unassigned         += 1;
          out.unassigned_um      += len * gcell_um;
          out.long_unassigned    += !is_low;
          band_unassigned        += 1;
          band_unassigned_gcells += len;
        }
        if (pick_layer < 0) {  // no track of any allowed layer in this band
          continue;
        }
        auto& P = pl[size_t(pick_layer)];
        for (int u = r.s; u <= r.e; ++u) {
          ++P.used[size_t(u)];
          ++P.occ[size_t(pick_track) * size_t(U) + size_t(u)];
        }
        P.last_end[size_t(pick_track)]  = std::max(P.last_end[size_t(pick_track)], r.e);
        const int l                     = dl[size_t(pick_layer)];
        auto&     ls                    = out.layers[size_t(l)];
        ls.runs                        += 1;
        ls.crossings                   += size_t(len);
        ls.um                          += len * gcell_um;
        if (runs_out) {
          gcell::Hints::Net::Panel_run pr;
          pr.layer      = int8_t(l);
          pr.horizontal = horizontal;
          pr.over       = over;
          pr.band       = band;
          pr.lo         = r.c0;
          pr.hi         = r.c1;
          pr.coord      = g.track_coord(l, P.first + pick_track);
          (*runs_out)[size_t(r.net)].push_back(pr);
        }
      }
      // the density bound of the panel: per border, the runs that cross it against the free tracks of every layer
      // and the long runs' own bound: their crossings against the free tracks of the layers they may take
      std::vector<int> cross(size_t(n), 0), cross_long(size_t(n), 0);
      for (const auto& r : runs) {
        const bool is_long = r.c1 - r.c0 > int(low_hops);
        for (int c = r.c0; c < r.c1; ++c) {
          ++cross[size_t(c)];
          cross_long[size_t(c)] += is_long;
        }
      }
      size_t              band_cross = 0, band_supply = 0, band_excess = 0;
      int                 worst = 0;
      std::vector<size_t> layer_cross(dl.size(), 0), layer_supply(dl.size(), 0);
      for (int c = 0; c + 1 < n; ++c) {
        const int u      = 2 * c + 1;
        int       supply = 0, supply_long = 0;
        for (size_t i = 0; i < dl.size(); ++i) {
          const auto& P    = pl[i];
          int         free = 0;
          for (int k = 0; k < P.T; ++k) {
            free += free_over(P, k, u, u);
          }
          const int s      = std::max(0, std::min(free, P.capu[size_t(u)]));
          supply          += s;
          supply_long     += escape && dl[i] == 0 ? 0 : s;
          layer_supply[i] += size_t(s);
          layer_cross[i]  += size_t(P.used[size_t(u)]);
        }
        band_cross         += size_t(cross[size_t(c)]);
        band_supply        += size_t(supply);
        const int x         = std::max(0, cross[size_t(c)] - supply);
        band_excess        += size_t(x);
        worst               = std::max(worst, x);
        out.borders_over   += x > 0;
        out.long_crossings += size_t(cross_long[size_t(c)]);
        out.long_supply    += size_t(supply_long);
        out.long_excess    += size_t(std::max(0, cross_long[size_t(c)] - supply_long));
      }
      for (size_t i = 0; i < dl.size(); ++i) {
        out.layers[size_t(dl[i])].supply += layer_supply[i];
      }
      out.crossings                                    += band_cross;
      out.supply                                       += band_supply;
      out.border_excess                                += band_excess;
      (horizontal ? out.crossings_h : out.crossings_v) += band_cross;
      (horizontal ? out.supply_h : out.supply_v)       += band_supply;
      (horizontal ? out.excess_h : out.excess_v)       += band_excess;
      out.panels                                       += 1;
      out.panels_short                                 += band_unassigned > 0;
      out.worst_panel_us = std::max(out.worst_panel_us, std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
      if (tsv) {
        tsv << (horizontal ? 'H' : 'V') << '\t' << band << '\t' << runs.size() << '\t' << band_unassigned << '\t'
            << band_unassigned_gcells << '\t' << band_cross << '\t' << band_supply << '\t' << band_excess << '\t' << worst;
        for (size_t l = 0; l < NL; ++l) {
          const auto it = std::ranges::find(dl, int(l));
          if (it == dl.end()) {
            tsv << "\t0\t0";
          } else {
            tsv << '\t' << layer_cross[size_t(it - dl.begin())] << '\t' << layer_supply[size_t(it - dl.begin())];
          }
        }
        tsv << '\n';
      }
    }
  }
  out.seconds = seconds_since(start);
  std::string per_layer;
  for (const auto& l : out.layers) {
    per_layer += std::format(" {}{} {} runs {:.0f} um {}/{} crossings",
                             l.name,
                             l.horizontal ? "(H)" : "(V)",
                             l.runs,
                             l.um,
                             l.crossings,
                             l.supply);
  }
  std::fprintf(stderr,
               "legroute panel: %zu panels (%zu short), %zu runs, %zu unassigned (%zu long), %.0f of %.0f um unassigned; border "
               "crossings %zu against %zu free tracks, %zu over on %zu borders (H %zu, V %zu); long runs %zu against %zu, %zu "
               "over;%s; %.3f s, "
               "worst panel %.0f us\n",
               out.panels,
               out.panels_short,
               out.runs,
               out.unassigned,
               out.long_unassigned,
               out.unassigned_um,
               out.run_um,
               out.crossings,
               out.supply,
               out.border_excess,
               out.borders_over,
               out.excess_h,
               out.excess_v,
               out.long_crossings,
               out.long_supply,
               out.long_excess,
               per_layer.c_str(),
               out.seconds,
               out.worst_panel_us);
}
}  // namespace livehd::placement::lr
