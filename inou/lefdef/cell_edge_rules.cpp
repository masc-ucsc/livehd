// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cell_edge_rules.hpp"

#include <algorithm>
#include <cctype>

#include "cut_rules.hpp"

namespace livehd::physical {
namespace {
class Edge_tokens {
  std::vector<std::string> words_;
  size_t                   pos_ = 0;

public:
  explicit Edge_tokens(const std::string& text) : words_(lef58_tokens(text)) {}
  bool done() const { return pos_ == words_.size(); }
  bool take(std::string_view token) {
    if (done() || words_[pos_] != token) {
      return false;
    }
    ++pos_;
    return true;
  }
  void need(std::string_view token) {
    if (!take(token)) {
      throw std::invalid_argument("expected " + std::string(token));
    }
  }
  std::string word() {
    if (done() || words_[pos_] == ";") {
      throw std::invalid_argument("incomplete statement");
    }
    return words_[pos_++];
  }
  double number() {
    const auto   token = word();
    const char*  begin = token.c_str();
    char*        end   = nullptr;
    const double n     = std::strtod(begin, &end);
    if (end == begin || *end != '\0' || !std::isfinite(n) || n < 0) {
      throw std::invalid_argument("invalid value " + token);
    }
    return n;
  }
};
// The height of one placement row under this master, in DBU. A multi-row master may name a site of its own
// height, so prefer the shortest core site that divides the master height.
double cell_row_height(const Technology& tech, const Macro& m, int64_t dbu) {
  const auto own = tech.sites.find(m.site);
  if (own == tech.sites.end()) {
    throw std::invalid_argument("CELLROW or HALFROW needs the SITE of the master");
  }
  const double total = exact_units(m.height, dbu);
  double       best  = exact_units(own->second.height, dbu);
  for (const auto& [name, site] : tech.sites) {
    std::string klass = site.klass;
    std::ranges::transform(klass, klass.begin(), [](unsigned char c) { return std::toupper(c); });
    if ((!klass.empty() && klass != "CORE") || !(site.height > 0)) {
      continue;
    }
    const double height = exact_units(site.height, dbu);
    const double rows   = total / height;
    if (height < best && rows >= 1 && rows == std::floor(rows)) {
      best = height;
    }
  }
  return best;
}
}  // namespace
Cell_edge_rules::Cell_edge_rules(const Technology& tech, int64_t dbu) {
  const auto table = tech.library_rules.find("LEF58_CELLEDGESPACINGTABLE");
  if (table == tech.library_rules.end()) {
    return;
  }
  std::map<std::string, size_t>                           types;
  std::vector<std::tuple<std::string, std::string, Rule>> entries;
  try {
    for (const auto& text : table->second) {
      Edge_tokens in(text);
      while (!in.done()) {
        in.need("CELLEDGESPACINGTABLE");
        in.take("NODEFAULT");
        do {
          in.need("EDGETYPE");
          const auto a = in.word(), b = in.word();
          types.emplace(a, 0);
          types.emplace(b, 0);
          const bool abutted = in.take("EXCEPTABUTTED");
          // The pair check conservatively applies conditional and optional spacings.
          in.take("EXCEPTNONFILLERINBETWEEN");
          in.take("OPTIONAL");
          in.take("SOFT");
          const bool exact    = in.take("EXACT");
          const auto distance = exact_units(in.number(), dbu);
          entries.emplace_back(a, b, Rule{distance, exact, abutted});
          reach_ = std::max(reach_, distance);
        } while (!in.take(";"));
      }
    }
  } catch (const std::exception& e) {
    throw std::invalid_argument(std::string("LEF58_CELLEDGESPACINGTABLE: ") + e.what());
  }
  for (size_t next = 0; auto& [name, id] : types) {
    id = next++;
  }
  types_ = types.size();
  rules_.resize(types_ * types_);
  for (const auto& [a, b, rule] : entries) {
    // Every entry of a repeated pair holds: a minimum spacing and each EXACT spacing forbid different gaps.
    // (OpenDB keeps only the last one.)
    rules_[types.at(a) * types_ + types.at(b)].push_back(rule);
    if (a != b) {
      rules_[types.at(b) * types_ + types.at(a)].push_back(rule);
    }
  }
  const auto default_type = types.find("DEFAULT");
  for (const auto& [name, m] : tech.macros) {
    if (!m.has_size || m.klass == "CORE SPACER" || m.virtual_proxy) {
      continue;
    }
    if (default_type == types.end()
        && std::ranges::none_of(m.properties, [](const auto& p) { return p.name == "LEF58_EDGETYPE"; })) {
      continue;
    }
    try {
      Master master{double(exact_units(m.width, dbu)), double(exact_units(m.height, dbu)), {}};
      using Spans = std::vector<std::pair<double, double>>;
      std::map<std::string, Spans> covered;
      const auto                   emit = [&](const std::string& side, std::optional<size_t> type, double lo, double hi) {
        if (!type || lo >= hi) {
          return;
        }
        const double x = side == "RIGHT" ? master.width : 0, y = side == "TOP" ? master.height : 0;
        const Rect   segment = side == "LEFT" || side == "RIGHT" ? Rect{x, lo, x, hi} : Rect{lo, y, hi, y};
        master.edges.push_back({*type, segment});
      };
      for (const auto& property : m.properties) {
        if (property.name != "LEF58_EDGETYPE") {
          continue;
        }
        Edge_tokens in(property.value);
        while (!in.done()) {
          in.need("EDGETYPE");
          const auto side = in.word(), type = in.word();
          const bool vertical = side == "LEFT" || side == "RIGHT";
          if (!vertical && side != "TOP" && side != "BOTTOM") {
            throw std::invalid_argument("invalid side " + side);
          }
          const double limit = vertical ? master.height : master.width;
          double       lo = 0, hi = limit;
          if (in.take("RANGE")) {
            lo = exact_units(in.number(), dbu);
            hi = exact_units(in.number(), dbu);
          } else {
            const bool half = in.take("HALFROW");
            if (half || in.take("CELLROW")) {
              const double row = in.number();
              if (!vertical || row < 1 || row != std::floor(row)) {
                throw std::invalid_argument("invalid row");
              }
              const double height = cell_row_height(tech, m, dbu) / (half ? 2. : 1.);
              lo                  = (row - 1) * height;
              hi                  = row * height;
            }
          }
          in.need(";");
          if (lo >= hi || hi > limit) {
            throw std::invalid_argument("invalid range");
          }
          covered[side].emplace_back(lo, hi);
          const auto id = types.find(type);
          emit(side, id == types.end() ? std::nullopt : std::optional(id->second), lo, hi);
        }
      }
      if (default_type != types.end()) {
        for (const std::string side : {"LEFT", "RIGHT", "TOP", "BOTTOM"}) {
          double start = 0;
          for (const auto& [lo, hi] : merge_intervals(covered[side])) {
            emit(side, default_type->second, start, lo);
            start = hi;
          }
          emit(side, default_type->second, start, (side == "LEFT" || side == "RIGHT") ? master.height : master.width);
        }
      }
      if (!master.edges.empty()) {
        masters_.emplace(name, std::move(master));
      }
    } catch (const std::exception& e) {
      throw std::invalid_argument("LEF58 cell edge rule on " + name + ": " + e.what());
    }
  }
}
bool Cell_edge_rules::conflict(const Master& ma, const Ann_place& ap, const Master& mb, const Ann_place& bp) const {
  const auto placed = [](const Edge& edge, const Master& m, const Ann_place& p) {
    return orient_rect(edge.segment, m.width, m.height, p.orientation).translated(p.x, p.y);
  };
  for (const auto& ea : ma.edges) {
    const Rect x = placed(ea, ma, ap);
    for (const auto& eb : mb.edges) {
      const auto& rules = rules_[ea.type * types_ + eb.type];
      if (rules.empty()) {
        continue;
      }
      const Rect y        = placed(eb, mb, bp);
      const bool vertical = x.xl == x.xh;
      if (vertical != (y.xl == y.xh)) {
        continue;
      }
      const double prl = vertical ? std::min(x.yh, y.yh) - std::max(x.yl, y.yl) : std::min(x.xh, y.xh) - std::max(x.xl, y.xl);
      const double gap = vertical ? std::abs(x.xl - y.xl) : std::abs(x.yl - y.yl);
      if (prl > 0 && std::ranges::any_of(rules, [gap](const Rule& rule) {
            return !(rule.except_abutted && gap == 0) && (rule.exact ? gap == rule.spacing : gap < rule.spacing);
          })) {
        return true;
      }
    }
  }
  return false;
}
bool Cell_edge_rules::conflict(const Component& a, const Ann_place& ap, const Component& b, const Ann_place& bp) const {
  if (rules_.empty()) {
    return false;
  }
  const auto ma = masters_.find(a.macro), mb = masters_.find(b.macro);
  return ma != masters_.end() && mb != masters_.end() && conflict(ma->second, ap, mb->second, bp);
}
void Cell_edge_rules::check(const Floorplan& fp) const {
  for_each_violation(fp, [](const Component& a, const Component& b) {
    throw std::runtime_error("LEF58 cell edge spacing violation: " + a.name + " / " + b.name);
  });
}
void Cell_edge_rules::for_each_violation(const Floorplan&                                               fp,
                                         const std::function<void(const Component&, const Component&)>& visit) const {
  if (empty()) {
    return;
  }
  // DEF components supply the origin and orientation. Their footprint comes from the LEF master.
  struct Item {
    const Component* cell;
    const Master*    master;
    double           xl, yl, xh, yh;
  };
  std::vector<Item> items;
  double            widest = 0;
  for (const auto& c : fp.components) {
    if (c.place.status == Status::UNPLACED) {
      continue;
    }
    const auto m = masters_.find(c.macro);
    if (m == masters_.end()) {
      continue;
    }
    const bool   swap  = swaps_axes(c.place.orientation);
    const double width = swap ? m->second.height : m->second.width, height = swap ? m->second.width : m->second.height;
    items.push_back({&c, &m->second, double(c.place.x), double(c.place.y), c.place.x + width, c.place.y + height});
    widest = std::max(widest, width);
  }
  // Cells of one row share their lower edge. Scan each cell against its own row and the rows that start within its
  // height plus the largest spacing; a lower neighbor finds the pair from its side.
  std::ranges::sort(items, [](const Item& a, const Item& b) { return std::pair{a.yl, a.xl} < std::pair{b.yl, b.xl}; });
  std::vector<size_t> rows{0};  // first item of each row, then the end
  for (size_t i = 1; i < items.size(); ++i) {
    if (items[i].yl != items[i - 1].yl) {
      rows.push_back(i);
    }
  }
  rows.push_back(items.size());
  for (size_t row = 0; row + 1 < rows.size(); ++row) {
    for (size_t i = rows[row]; i < rows[row + 1]; ++i) {
      const auto& a = items[i];
      for (size_t other = row; other + 1 < rows.size() && items[rows[other]].yl <= a.yh + reach_; ++other) {
        const auto begin = items.begin() + (other == row ? i + 1 : rows[other]), end = items.begin() + rows[other + 1];
        for (auto b = std::lower_bound(begin, end, a.xl - reach_ - widest, [](const Item& item, double x) { return item.xl < x; });
             b != end && b->xl <= a.xh + reach_;
             ++b) {
          if (b->xh + reach_ < a.xl || !conflict(*a.master, a.cell->place, *b->master, b->cell->place)) {
            continue;
          }
          if (b->xl < a.xl) {
            visit(*b->cell, *a.cell);
          } else {
            visit(*a.cell, *b->cell);
          }
        }
      }
    }
  }
}
}  // namespace livehd::physical
