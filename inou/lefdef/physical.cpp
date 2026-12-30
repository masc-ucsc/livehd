// This file is distributed under the BSD 3-Clause License. See LICENSE for
// details.
#include "physical.hpp"
#include "tech_profile.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

#include "core/diag.hpp"
#include "cut_rules.hpp"
#include "fnv1a.hpp"
#include "routing_geometry.hpp"
#include "metal_properties.hpp"
#include "routing_rules.hpp"
#include "third_party/misc/def/def/defrReader.hpp"
#include "third_party/misc/lef/lef/lefrReader.hpp"

namespace livehd::physical {
namespace {
using namespace LefDefParser;
// The Si2 readers have process-global callback/configuration state.
std::mutex reader_mutex;
// The last error text of a reader, for the exception about the file. The log
// functions of the readers carry no caller data. The text goes to stderr too.
std::string reader_message;  // guarded by reader_mutex
void note_reader_message(const char *text) {
  reader_message.clear();
  std::istringstream words(text);
  for (std::string word; words >> word;) {
    reader_message += (reader_message.empty() ? "" : " ") + word;
  }
}
void keep_reader_message(const char *text) {
  std::fputs(text, stderr);
  note_reader_message(text);
}
struct FileCloser {
  void operator()(FILE *file) const noexcept { std::fclose(file); }
};
using File = std::unique_ptr<FILE, FileCloser>;
File open_file(const std::string &path) {
  File file(std::fopen(path.c_str(), "r"));
  if (!file) {
    throw std::runtime_error("cannot open physical input: " + path);
  }
  return file;
}
struct LefContext {
  Technology tech;
  bool fixed_mask = false;
  std::string macro, error;
  std::set<std::string> file_macros;
  bool skip_macro = false;
  std::map<std::string, double> spacing_limit;
};
int units_cb(lefrCallbackType_e, lefiUnits *units, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  if (units->hasDatabase()) {
    c.tech.dbu = std::llround(units->databaseNumber());
  }
  return 0;
}
int manufacturing_grid_cb(lefrCallbackType_e, double grid, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  if (!std::isfinite(grid) || grid <= 0 ||
      (c.tech.manufacturing_grid > 0 &&
       std::abs(c.tech.manufacturing_grid - grid) > 1e-12)) {
    c.error = "invalid or conflicting LEF MANUFACTURINGGRID";
    return 1;
  }
  c.tech.manufacturing_grid = grid;
  return 0;
}
int fixed_mask_cb(lefrCallbackType_e, int value, lefiUserData data) {
  static_cast<LefContext *>(data)->fixed_mask = value != 0;
  return 0;
}
int min_spacing_cb(lefrCallbackType_e, lefiUseMinSpacing *rule,
                   lefiUserData data) {
  if (std::string_view(rule->name()) == "PIN") {
    static_cast<LefContext *>(data)->tech.use_min_spacing_pin =
        rule->value() != 0;
  }
  if (std::string_view(rule->name()) == "OBS") {
    static_cast<LefContext *>(data)->tech.use_min_spacing_obs =
        rule->value() != 0;
  }
  return 0;
}
int clearance_cb(lefrCallbackType_e, const char *value, lefiUserData data) {
  static_cast<LefContext *>(data)->tech.clearance_measure =
      std::string_view(value) == "MAXXY" ? Clearance_measure::max_xy
                                         : Clearance_measure::euclidean;
  return 0;
}
int site_cb(lefrCallbackType_e, lefiSite *site, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  Site def{site->sizeX(), site->sizeY(), site->hasXSymmetry() != 0,
           site->hasYSymmetry() != 0, site->has90Symmetry() != 0};
  if (site->hasClass()) {
    def.klass = site->siteClass();
  }
  for (int i = 0; i < site->numSites(); ++i) {
    def.row_pattern.emplace_back(site->siteName(i),
                                 parse_orientation(site->siteOrientStr(i)));
  }
  c.tech.sites[site->name()] = std::move(def);
  return 0;
}
// Rectangles of one pin or of one macro's obstructions. A compiled memory lists a few million; the bound stops a runaway
// ITERATE, not a large abstract.
constexpr size_t max_geometry_pieces = 8000000;
// Strips per diagonal polygon edge. A longer edge (an inductor turn, a guard
// ring corner) gets taller strips: that only widens the enclosure of an
// obstruction and narrows the landing of a pin.
constexpr int64_t max_diagonal_strips = 1024;
std::vector<Rect> polygon_rectangles(int n, const double *x, const double *y,
                                     int64_t dbu, bool require_dbu = true,
                                     std::vector<Rect> *fringe = nullptr);
bool manhattan_polygon(int n, const double *x, const double *y) {
  for (int i = 0, j = n - 1; i < n; j = i++) {
    if (x[i] != x[j] && y[i] != y[j]) {
      return false;
    }
  }
  return true;
}
int lef_via_cb(lefrCallbackType_e, lefiVia *source, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  Lef_via via;
  via.is_default = source->hasDefault();
  if (source->hasResistance()) {
    via.resistance = source->resistance();
  }
  if (source->hasViaRule()) {
    if (source->hasCutPattern()) {
      via.unsupported.insert("generated VIA PATTERN");
    } else {
      try {
        Generated_via g;
        const auto units = [&](double n) {
          const auto value = rounded_dbu(n * c.tech.dbu, 1e-6);
          if (!value) {
            throw std::invalid_argument("off-grid generated LEF VIA");
          }
          return *value;
        };
        g.rule = source->viaRuleName();
        g.layers = {source->botMetalLayer(), source->cutLayer(),
                    source->topMetalLayer()};
        g.cut_size = {units(source->xCutSize()), units(source->yCutSize())};
        g.cut_spacing = {units(source->xCutSpacing()),
                         units(source->yCutSpacing())};
        g.enclosure = {units(source->xBotEnc()), units(source->yBotEnc()),
                       units(source->xTopEnc()), units(source->yTopEnc())};
        if (source->hasRowCol()) {
          g.row_col = {{source->numCutRows(), source->numCutCols()}};
        }
        if (source->hasOrigin()) {
          g.origin = {{units(source->xOffset()), units(source->yOffset())}};
        }
        if (source->hasOffset()) {
          g.offset = {{units(source->xBotOffset()), units(source->yBotOffset()),
                       units(source->xTopOffset()),
                       units(source->yTopOffset())}};
        }
        via.shapes = generated_via_geometry(g, c.tech);
        size_t cut = 0;
        for (auto &shape : via.shapes) {
          const auto r = shape.rect;
          const double dbu = c.tech.dbu;
          shape.rect = {r.xl / dbu, r.yl / dbu, r.xh / dbu, r.yh / dbu};
          if (shape.layer == g.layers[1] &&
              c.tech.layer_masks.contains(shape.layer)) {
            const size_t cols = g.row_col ? (*g.row_col)[1] : 1;
            shape.obstruction_rule.mask =
                1 +
                (cut / cols + cut % cols) % c.tech.layer_masks.at(shape.layer);
            ++cut;
          }
        }
      } catch (const std::exception &error) {
        via.unsupported.insert(error.what());
      }
    }
  }
  via.top_of_stack = source->hasTopOfStack();
  if (source->hasForeign()) {
    via.foreign_name = source->foreign();
    if (source->hasForeignPnt()) {
      via.foreign_origin.emplace(source->foreignX(), source->foreignY());
    }
    if (source->hasForeignOrient()) {
      via.foreign_orientation = parse_orientation(source->foreignOrientStr());
    }
  }
  for (int p = 0; p < source->numProperties(); ++p) {
    via.properties.emplace(source->propName(p), source->propValue(p));
  }
  for (int l = 0; l < source->numLayers(); ++l) {
    for (int i = 0; i < source->numPolygons(l); ++i) {
      const auto poly = source->getPolygon(l, i);
      if (!manhattan_polygon(poly.numPoints, poly.x, poly.y)) {
        via.unsupported.insert("diagonal VIA POLYGON");
      }
      try {
        for (const auto &box :
             polygon_rectangles(poly.numPoints, poly.x, poly.y, c.tech.dbu)) {
          Shape shape{source->layerName(l), box};
          shape.obstruction_rule.mask = source->polyColorMask(l, i);
          via.shapes.push_back(shape);
        }
      } catch (const std::exception &error) {
        via.unsupported.insert(error.what());
      }
    }
    for (int r = 0; r < source->numRects(l); ++r) {
      Shape shape{source->layerName(l),
                  {source->xl(l, r), source->yl(l, r), source->xh(l, r),
                   source->yh(l, r)}};
      shape.obstruction_rule.mask = source->rectColorMask(l, r);
      via.shapes.push_back(shape);
    }
  }
  if (via.shapes.empty()) {
    via.unsupported.insert("no explicit rectangular geometry");
  }
  const auto [it, inserted] = c.tech.vias.emplace(source->name(), via);
  if (!inserted && it->second != via) {
    c.error = "conflicting LEF VIA: " + std::string(source->name());
    return 1;
  }
  return 0;
}
Same_net_spacing same_net_rule(const lefiSpacing &rule) {
  return {rule.name1(), rule.name2(), rule.distance(), rule.hasStack() != 0};
}
int same_net_cb(lefrCallbackType_e, lefiSpacing *rule, lefiUserData data) {
  static_cast<LefContext *>(data)->tech.same_net_spacing.push_back(
      same_net_rule(*rule));
  return 0;
}
int lef_ndr_cb(lefrCallbackType_e kind, lefiNonDefault *source,
               lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  Lef_ndr rule;
  rule.hard = source->hasHardspacing();
  for (int i = 0; i < source->numLayers(); ++i) {
    auto &layer = rule.layers[source->layerName(i)];
    if (source->hasLayerWidth(i)) {
      layer.width = source->layerWidth(i);
    }
    if (source->hasLayerSpacing(i)) {
      layer.spacing = source->layerSpacing(i);
    }
    if (source->hasLayerWireExtension(i)) {
      layer.wire_extension = source->layerWireExtension(i);
    }
    if (source->hasLayerResistance(i)) {
      layer.resistance = source->layerResistance(i);
    }
    if (source->hasLayerCapacitance(i)) {
      layer.capacitance = source->layerCapacitance(i);
    }
    if (source->hasLayerEdgeCap(i)) {
      layer.edge_cap = source->layerEdgeCap(i);
    }
    if (source->hasLayerDiagWidth(i)) {
      layer.diagonal_width = source->layerDiagWidth(i);
    }
  }
  for (int i = 0; i < source->numVias(); ++i) {
    auto *via = source->viaRule(i);
    if (lef_via_cb(kind, via, data)) {
      return 1;
    }
    rule.vias.emplace_back(via->name());
  }
  for (int i = 0; i < source->numUseVia(); ++i) {
    rule.use_vias.emplace_back(source->viaName(i));
  }
  for (int i = 0; i < source->numUseViaRule(); ++i) {
    rule.use_via_rules.emplace_back(source->viaRuleName(i));
  }
  for (int i = 0; i < source->numMinCuts(); ++i) {
    rule.min_cuts.emplace(source->cutLayerName(i), source->numCuts(i));
  }
  for (int i = 0; i < source->numSpacingRules(); ++i) {
    rule.same_net.push_back(same_net_rule(*source->spacingRule(i)));
  }
  const auto [it, added] =
      c.tech.nondefault_rules.emplace(source->name(), rule);
  if (!added && it->second != rule) {
    c.error = "conflicting LEF NONDEFAULTRULE: " + std::string(source->name());
    return 1;
  }
  return 0;
}
int via_rule_cb(lefrCallbackType_e, lefiViaRule *source, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  Via_rule rule;
  rule.generate = source->hasGenerate();
  rule.is_default = source->hasDefault();
  for (int p = 0; p < source->numProps(); ++p) {
    rule.unsupported.insert("PROPERTY " + std::string(source->propName(p)));
  }
  for (int i = 0; i < source->numVias(); ++i) {
    rule.vias.emplace_back(source->viaName(i));
  }
  for (int i = 0; i < source->numLayers(); ++i) {
    const auto *src = source->layer(i);
    Via_rule_layer layer;
    layer.name = src->name();
    if (src->hasDirection()) {
      layer.direction = src->isHorizontal() ? "HORIZONTAL" : "VERTICAL";
    }
    if (src->hasEnclosure()) {
      layer.enclosure = {src->enclosureOverhang1(), src->enclosureOverhang2()};
    }
    if (src->hasWidth()) {
      layer.width = {src->widthMin(), src->widthMax()};
    }
    if (src->hasSpacing()) {
      // VIARULE spacing is cut pitch; CUT-layer SPACING is edge-to-edge.
      layer.spacing = {src->spacingStepX(), src->spacingStepY()};
    }
    if (src->hasRect()) {
      layer.cut = {src->xl(), src->yl(), src->xh(), src->yh()};
    }
    if (src->hasResistance()) {
      layer.resistance = src->resistance();
    }
    if (src->hasOverhang() || src->hasMetalOverhang()) {
      rule.unsupported.insert("legacy OVERHANG");
    }
    rule.layers.push_back(std::move(layer));
  }
  const auto [it, inserted] = c.tech.via_rules.emplace(source->name(), rule);
  if (!inserted && it->second != rule) {
    c.error = "conflicting LEF VIARULE: " + std::string(source->name());
    return 1;
  }
  return 0;
}
// A LEF57 property has the grammar of the LEF58 one of the same name, which
// replaces it when a layer has both.
// Calls add(name, text) for each property of a layer. A LEF57 name stands for
// the LEF58 property of the same kind, which replaces it when both are given.
template <typename Add>
void each_layer_property(const lefiLayer &layer, Add &&add) {
  std::set<std::string> names;
  for (int i = 0; i < layer.numProps(); ++i) {
    names.insert(layer.propName(i));
  }
  for (int i = 0; i < layer.numProps(); ++i) {
    std::string name = layer.propName(i);
    if (name.starts_with("LEF57_") && !name.starts_with("LEF57_ANTENNA")) {
      name = "LEF58_" + name.substr(6);
      if (names.contains(name)) {
        continue;
      }
    }
    add(name, layer.propValue(i));
  }
}
void add_metal_properties(Metal_rules &rules, const lefiLayer &layer) {
  each_layer_property(layer, [&](const std::string &name, const char *text) {
    add_lef58_metal_property(rules, name, text);
  });
}
void add_cut_properties(Cut_layer &cut, const lefiLayer &layer) {
  each_layer_property(layer, [&](const std::string &name, const char *text) {
    cut.properties[name].emplace_back(text);
    cut.unsupported.insert("PROPERTY " + name);
  });
}
Metal_rules metal_rules(lefiLayer *layer) {
  Metal_rules rules;
  rules.loaded = true;
  if (layer->hasArea()) {
    rules.area = layer->area();
  }
  if (layer->hasMinwidth()) {
    rules.min_width = layer->minwidth();
  }
  if (layer->hasMaxwidth()) {
    rules.max_width = layer->maxwidth();
  }
  for (int i = 0; i < layer->numSpacing(); ++i) {
    // These qualifiers describe metal of one net, or thin metal joined to a
    // wide wire: a pair of nets shows neither.
    const char *context =
        layer->hasSpacingNotchLength(i) || layer->hasSpacingEndOfNotchWidth(i)
            ? "SPACING of a notch"
        : layer->hasSpacingSamenet(i) || layer->hasSpacingSamenetPGonly(i)
            ? "SPACING SAMENET"
        : layer->hasSpacingRangeInfluence(i) ||
                layer->hasSpacingRangeInfluenceRange(i)
            ? "SPACING RANGE INFLUENCE"
            : nullptr;
    if (context) {
      rules.unchecked.insert(context);
      continue;
    }
    Metal_spacing rule;
    rule.distance = layer->spacing(i);
    if (layer->hasSpacingRange(i)) {
      rule.range = {layer->spacingRangeMin(i), layer->spacingRangeMax(i)};
    }
    if (layer->hasSpacingRangeRange(i)) {
      rule.other_range = {layer->spacingRangeRangeMin(i),
                          layer->spacingRangeRangeMax(i)};
    }
    if (layer->hasSpacingEndOfLine(i)) {
      Eol_spacing eol;
      eol.width = layer->spacingEolWidth(i);
      eol.within = layer->spacingEolWithin(i);
      if (layer->hasSpacingParellelEdge(i)) {
        eol.parallel_edge = {layer->spacingParSpace(i),
                             layer->spacingParWithin(i)};
      }
      eol.two_edges = layer->hasSpacingTwoEdges(i);
      rule.eol = eol;
    }
    // LENGTHTHRESHOLD only narrows where the distance is needed: always keep it.
    // The rest belongs to cut layers.
    if (layer->hasSpacingName(i) || layer->hasSpacingLayerStack(i) ||
        layer->hasSpacingAdjacent(i) || layer->hasSpacingCenterToCenter(i) ||
        layer->hasSpacingParallelOverlap(i) || layer->hasSpacingArea(i) ||
        layer->hasSpacingAdjacentExcept(i)) {
      rules.unsupported.insert("qualified SPACING");
    }
    rules.spacing.push_back(rule);
  }
  for (int i = 0; i < layer->numSpacingTable(); ++i) {
    auto *table = layer->spacingTable(i);
    if (!table->isParallel()) {
      if (table->isInfluence()) {
        auto *src = table->influence();
        for (int j = 0; j < src->numInfluenceEntry(); ++j) {
          rules.influence.push_back(
              {src->width(j), src->distance(j), src->spacing(j)});
        }
        rules.unchecked.insert("SPACINGTABLE INFLUENCE");
        continue;
      }
      const auto &src = *table->twoWidths();
      Two_widths_spacing two;
      bool valid = src.numWidth() > 0;
      for (int j = 0; j < src.numWidth(); ++j) {
        const auto w = src.width(j);
        const auto prl = src.hasWidthPRL(j) ? src.widthPRL(j) : 0;
        valid &= src.numWidthSpacing(j) == src.numWidth() && w >= 0 &&
                 prl >= 0 && (two.rows.empty() || w >= two.rows.back().width);
        auto &row = two.rows.emplace_back(w, prl, std::vector<double>{});
        for (int k = 0; k < src.numWidthSpacing(j); ++k) {
          const auto distance = src.widthSpacing(j, k);
          valid &= distance >= 0 && std::isfinite(distance);
          row.spacing.push_back(distance);
        }
      }
      if (valid) {
        rules.two_widths.push_back(std::move(two));
      } else {
        rules.unsupported.insert("malformed SPACINGTABLE TWOWIDTHS");
      }
      continue;
    }
    const auto *source = table->parallel();
    Parallel_spacing table_rule;
    for (int j = 0; j < source->numLength(); ++j) {
      table_rule.lengths.push_back(source->length(j));
    }
    for (int j = 0; j < source->numWidth(); ++j) {
      table_rule.widths.push_back(source->width(j));
      auto &row = table_rule.spacing.emplace_back();
      for (int k = 0; k < source->numLength(); ++k) {
        row.push_back(source->widthSpacing(j, k));
      }
    }
    rules.parallel.push_back(std::move(table_rule));
  }
  for (int i = 0; i < layer->numMinSize(); ++i) {
    rules.min_size.push_back({layer->minSizeWidth(i), layer->minSizeLength(i)});
  }
  for (int i = 0; i < layer->numMinstep(); ++i) {
    Min_step rule;
    rule.distance = layer->minstep(i);
    if (layer->hasMinstepType(i)) {
      rule.type = layer->minstepType(i);
    }
    if (layer->hasMinstepLengthsum(i)) {
      rule.length_sum = layer->minstepLengthsum(i);
    }
    if (layer->hasMinstepMaxedges(i)) {
      rule.max_edges = layer->minstepMaxedges(i);
    }
    if (layer->hasMinstepMinAdjLength(i)) {
      rule.adjacent_length = layer->minstepMinAdjLength(i);
    }
    if (layer->hasMinstepMinBetLength(i)) {
      rule.between_length = layer->minstepMinBetLength(i);
    }
    rule.same_corners = layer->hasMinstepXSameCorners(i);
    rules.min_step.push_back(rule);
  }
  add_metal_properties(rules, *layer);
  // DIAGPITCH, DIAGWIDTH, DIAGSPACING and DIAGMINEDGELENGTH bind 45-degree
  // metal only, which is never made here.
  for (int i = 0; i < layer->numMinimumcut(); ++i) {
    Minimum_cut rule{layer->minimumcut(i), layer->minimumcutWidth(i)};
    if (layer->hasMinimumcutConnection(i)) {
      rule.connection = layer->minimumcutConnection(i);
    }
    if (layer->hasMinimumcutWithin(i)) {
      rule.within = layer->minimumcutWithin(i);
    }
    if (layer->hasMinimumcutNumCuts(i)) {
      rule.length_within.emplace(layer->minimumcutLength(i),
                                 layer->minimumcutDistance(i));
    }
    // The via builders count the cuts of a via on a wide wire
    // (meets_minimum_cuts). LENGTH is about thin wires joined to a wide one.
    if (rule.length_within) {
      rules.unchecked.insert("MINIMUMCUT LENGTH WITHIN");
      continue;
    }
    rules.minimum_cut.push_back(rule);
  }
  for (int i = 0; i < layer->numMinenclosedarea(); ++i) {
    rules.min_enclosed_area.emplace_back(
        layer->minenclosedarea(i),
        layer->hasMinenclosedareaWidth(i)
            ? std::optional(layer->minenclosedareaWidth(i))
            : std::nullopt);
  }
  if (layer->hasProtrusion()) {
    rules.protrusion = {layer->protrusionWidth1(), layer->protrusionLength(),
                        layer->protrusionWidth2()};
    // A wire of the default width is no narrow protrusion.
    if (layer->width() < layer->protrusionWidth1() - 1e-12) {
      rules.unchecked.insert("PROTRUSIONWIDTH");
    }
  }
  return rules;
}
int layer_cb(lefrCallbackType_e, lefiLayer *layer, lefiUserData data) {
  auto &context = *static_cast<LefContext *>(data);
  for (int i = 0; i < layer->numProps(); ++i) {
    if (std::string_view(layer->propName(i)) == "LEF58_REGION") {
      // A region annotation does not participate in the physical routing stack.
      context.tech.other_layer_properties[layer->name()][layer->propName(i)]
          .emplace_back(layer->propValue(i));
      return 0;
    }
  }
  // A LAYER without TYPE that names a known layer extends it with properties.
  // It never retypes the layer or replaces rules read earlier. A new layer
  // without TYPE is a routing layer, as in OpenDB.
  const bool extension =
      !layer->hasType() && context.tech.layer_types.contains(layer->name());
  if (!extension) {
    context.tech.layer_types[layer->name()] =
        layer->hasType() ? layer->type() : "ROUTING";
  }
  const std::string layer_type = context.tech.layer_types.at(layer->name());
  if (layer_type != "CUT" && layer_type != "ROUTING") {
    for (int i = 0; i < layer->numProps(); ++i) {
      context.tech.other_layer_properties[layer->name()][layer->propName(i)]
          .emplace_back(layer->propValue(i));
    }
  }
  for (int i = 0; i < layer->numAntennaModel(); ++i) {
    const auto &model = *layer->antennaModel(i);
    auto &antenna =
        context.tech.layer_antenna[layer->name()][model.antennaOxide()];
    antenna.area_diffuse_only = model.hasAntennaAreaFactorDUO();
    antenna.side_diffuse_only = model.hasAntennaSideAreaFactorDUO();
    antenna.cumulative_routing_plus_cut = model.hasAntennaCumRoutingPlusCut();
    const auto factor = [&](const char *keyword, auto has, auto get) {
      if ((model.*has)()) {
        antenna.factors.emplace(keyword, (model.*get)());
      }
    };
    const auto curve = [&](const char *keyword, lefiAntennaPWL *pwl) {
      if (pwl) {
        auto &points = antenna.curves[keyword];
        for (int j = 0; j < pwl->numPWL(); ++j) {
          points.emplace_back(pwl->PWLdiffusion(j), pwl->PWLratio(j));
        }
      }
    };
    factor("ANTENNAAREARATIO", &lefiAntennaModel::hasAntennaAreaRatio,
           &lefiAntennaModel::antennaAreaRatio);
    factor("ANTENNADIFFAREARATIO", &lefiAntennaModel::hasAntennaDiffAreaRatio,
           &lefiAntennaModel::antennaDiffAreaRatio);
    factor("ANTENNACUMAREARATIO", &lefiAntennaModel::hasAntennaCumAreaRatio,
           &lefiAntennaModel::antennaCumAreaRatio);
    factor("ANTENNACUMDIFFAREARATIO",
           &lefiAntennaModel::hasAntennaCumDiffAreaRatio,
           &lefiAntennaModel::antennaCumDiffAreaRatio);
    factor("ANTENNAAREAFACTOR", &lefiAntennaModel::hasAntennaAreaFactor,
           &lefiAntennaModel::antennaAreaFactor);
    factor("ANTENNASIDEAREARATIO", &lefiAntennaModel::hasAntennaSideAreaRatio,
           &lefiAntennaModel::antennaSideAreaRatio);
    factor("ANTENNADIFFSIDEAREARATIO",
           &lefiAntennaModel::hasAntennaDiffSideAreaRatio,
           &lefiAntennaModel::antennaDiffSideAreaRatio);
    factor("ANTENNACUMSIDEAREARATIO",
           &lefiAntennaModel::hasAntennaCumSideAreaRatio,
           &lefiAntennaModel::antennaCumSideAreaRatio);
    factor("ANTENNACUMDIFFSIDEAREARATIO",
           &lefiAntennaModel::hasAntennaCumDiffSideAreaRatio,
           &lefiAntennaModel::antennaCumDiffSideAreaRatio);
    factor("ANTENNASIDEAREAFACTOR", &lefiAntennaModel::hasAntennaSideAreaFactor,
           &lefiAntennaModel::antennaSideAreaFactor);
    factor("ANTENNAGATEPLUSDIFF", &lefiAntennaModel::hasAntennaGatePlusDiff,
           &lefiAntennaModel::antennaGatePlusDiff);
    factor("ANTENNAAREAMINUSDIFF", &lefiAntennaModel::hasAntennaAreaMinusDiff,
           &lefiAntennaModel::antennaAreaMinusDiff);
    if (model.hasAntennaDiffAreaRatioPWL()) {
      curve("ANTENNADIFFAREARATIO", model.antennaDiffAreaRatioPWL());
    }
    if (model.hasAntennaCumDiffAreaRatioPWL()) {
      curve("ANTENNACUMDIFFAREARATIO", model.antennaCumDiffAreaRatioPWL());
    }
    if (model.hasAntennaDiffSideAreaRatioPWL()) {
      curve("ANTENNADIFFSIDEAREARATIO", model.antennaDiffSideAreaRatioPWL());
    }
    if (model.hasAntennaCumDiffSideAreaRatioPWL()) {
      curve("ANTENNACUMDIFFSIDEAREARATIO",
            model.antennaCumDiffSideAreaRatioPWL());
    }
    if (model.hasAntennaAreaDiffReducePWL()) {
      curve("ANTENNAAREADIFFREDUCE", model.antennaAreaDiffReducePWL());
    }
  }
  if (layer->hasMask()) {
    if (layer->mask() <= 0) {
      context.error =
          "invalid LEF layer mask count: " + std::string(layer->name());
      return 1;
    }
    context.tech.layer_masks[layer->name()] = layer->mask();
  }
  auto &limit = context.spacing_limit[layer->name()];
  for (int i = 0; i < layer->numSpacing(); ++i) {
    limit = std::max(limit, layer->spacing(i));
  }
  for (int i = 0; i < layer->numSpacingTable(); ++i) {
    const auto *table = layer->spacingTable(i);
    if (table->isInfluence()) {
      auto *src = table->influence();
      for (int j = 0; j < src->numInfluenceEntry(); ++j) {
        limit = std::max(limit, src->spacing(j));
      }
    } else if (table->isParallel()) {
      auto *src = table->parallel();
      for (int j = 0; j < src->numWidth(); ++j) {
        for (int k = 0; k < src->numLength(); ++k) {
          limit = std::max(limit, src->widthSpacing(j, k));
        }
      }
    } else {
      auto *src = table->twoWidths();
      for (int j = 0; j < src->numWidth(); ++j) {
        for (int k = 0; k < src->numWidthSpacing(j); ++k) {
          limit = std::max(limit, src->widthSpacing(j, k));
        }
      }
    }
  }
  if (layer->hasSpacingTableOrtho()) {
    auto *table = layer->orthogonal();
    for (int i = 0; i < table->numOrthogonal(); ++i) {
      limit = std::max(limit, table->orthoSpacing(i));
    }
  }
  for (int i = 0; i < layer->numProps(); ++i) {
    if (std::string_view(layer->propName(i)).find("SPACING") !=
        std::string_view::npos) {
      // Extension tables may specify a larger maximum than the classic rules.
      limit = std::numeric_limits<double>::infinity();
    }
  }
  if (extension) {
    if (const auto cut = context.tech.cut_layers.find(layer->name());
        layer_type == "CUT" && cut != context.tech.cut_layers.end()) {
      add_cut_properties(cut->second, *layer);
    } else if (const auto metal = context.tech.layers.find(layer->name());
               layer_type == "ROUTING" && metal != context.tech.layers.end()) {
      add_metal_properties(metal->second.rules, *layer);
    }
    return 0;
  }
  if (layer->hasType() && std::string_view(layer->type()) == "CUT") {
    Cut_layer cut;
    if (layer->hasWidth()) {
      cut.width = layer->width();
    }
    for (int i = 0; i < layer->numSpacing(); ++i) {
      if (layer->hasSpacingName(i) || layer->hasSpacingLayerStack(i) ||
          layer->hasSpacingAdjacent(i) || layer->hasSpacingCenterToCenter(i) ||
          layer->hasSpacingParallelOverlap(i) || layer->hasSpacingArea(i) ||
          layer->hasSpacingAdjacentExcept(i) || layer->hasSpacingSamenet(i) ||
          layer->hasSpacingSamenetPGonly(i)) {
        auto &rule = cut.qualified_spacing.emplace_back();
        rule.distance = layer->spacing(i);
        if (layer->hasSpacingName(i)) {
          rule.other_layer = layer->spacingName(i);
        }
        if (layer->hasSpacingArea(i)) {
          rule.area = layer->spacingArea(i);
        }
        if (layer->hasSpacingAdjacent(i)) {
          rule.adjacent.emplace(layer->spacingAdjacentCuts(i),
                                layer->spacingAdjacentWithin(i));
        }
        rule.center_to_center = layer->hasSpacingCenterToCenter(i);
        rule.stack = layer->hasSpacingLayerStack(i);
        rule.parallel_overlap = layer->hasSpacingParallelOverlap(i);
        rule.same_net = layer->hasSpacingSamenet(i);
        rule.pg_only = layer->hasSpacingSamenetPGonly(i);
        rule.except_same_pg = layer->hasSpacingAdjacentExcept(i);
        // Spacing against the cuts of a cut layer read before this one is
        // inter-layer cut spacing (cut_cross_spacing). Against a metal, or a
        // layer still to come, there is no model; nor for the rule of the
        // supply nets alone (SAMENET PGONLY), which no signal cut has to keep.
        if ((!rule.other_layer.empty() || rule.stack) &&
            (!context.tech.cut_layers.contains(rule.other_layer) ||
             rule.pg_only)) {
          cut.unsupported.insert("cross-layer cut SPACING");
        }
      } else {
        cut.spacing.push_back(layer->spacing(i));
      }
    }
    if (layer->hasSpacingTableOrtho()) {
      auto *table = layer->orthogonal();
      for (int i = 0; i < table->numOrthogonal(); ++i) {
        cut.orthogonal_spacing.emplace_back(table->cutWithin(i),
                                            table->orthoSpacing(i));
      }
    }
    if (layer->hasArraySpacing()) {
      auto &array = cut.array_spacing.emplace(layer->hasLongArray() != 0,
                                              layer->cutSpacing());
      if (layer->hasViaWidth()) {
        array.width = layer->viaWidth();
      }
      for (int i = 0; i < layer->numArrayCuts(); ++i) {
        array.cuts.emplace_back(layer->arrayCuts(i), layer->arraySpacing(i));
      }
    }
    for (int i = 0; i < layer->numEnclosure(); ++i) {
      const std::string side =
          layer->hasEnclosureRule(i) ? layer->enclosureRule(i) : "";
      const double first = layer->enclosureOverhang1(i),
                   second = layer->enclosureOverhang2(i);
      if (!std::isfinite(first) || !std::isfinite(second) || first < 0 ||
          second < 0) {
        throw std::invalid_argument("invalid LEF cut enclosure");
      }
      if (layer->hasEnclosureWidth(i) || layer->hasEnclosureMinLength(i) ||
          layer->hasEnclosureExceptExtraCut(i)) {
        Cut_enclosure enc{side, first, second, {}, {}, {}};
        if (layer->hasEnclosureWidth(i)) {
          enc.width = layer->enclosureMinWidth(i);
        }
        if (layer->hasEnclosureMinLength(i)) {
          enc.length = layer->enclosureMinLength(i);
        }
        if (layer->hasEnclosureExceptExtraCut(i)) {
          enc.except_extra_cut = layer->enclosureExceptExtraCut(i);
        }
        cut.qualified_enclosures.push_back(enc);
        continue;
      }
      for (int above = 0; above < 2; ++above) {
        if (side.empty() || side == (above ? "ABOVE" : "BELOW")) {
          auto &enc = cut.enclosure[above];
          enc[0] = std::max(enc[0], std::min(first, second));
          enc[1] = std::max(enc[1], std::max(first, second));
        }
      }
    }
    // PREFERENCLOSURE is a yield recommendation above the minimum ENCLOSURE,
    // not a rule: it restricts nothing.

    if (layer->hasArea()) {
      cut.unsupported.insert("AREA");
    }
    if (layer->hasResistancePerCut()) {
      cut.resistance = layer->resistancePerCut();
    } else if (layer->hasResistance()) {
      cut.resistance = layer->resistance();
    }
    add_cut_properties(cut, *layer);
    auto &c = *static_cast<LefContext *>(data);
    const auto [it, inserted] = c.tech.cut_layers.emplace(layer->name(), cut);
    if (!inserted && it->second != cut) {
      c.error = "conflicting LEF CUT layer: " + std::string(layer->name());
      return 1;
    }
    return 0;
  }
  if (layer->hasType() && std::string_view(layer->type()) == "IMPLANT") {
    auto &c = *static_cast<LefContext *>(data);
    Implant_layer rule;
    rule.width = layer->hasWidth() ? layer->width() : 0;
    for (int i = 0; i < layer->numSpacing(); ++i) {
      const std::string target =
          layer->hasSpacingName(i) ? layer->spacingName(i) : layer->name();
      rule.spacing[target] = std::max(rule.spacing[target], layer->spacing(i));
    }
    const auto [it, inserted] =
        c.tech.implant_layers.emplace(layer->name(), rule);
    if (!inserted && it->second != rule) {
      c.error = "conflicting LEF IMPLANT layer: " + std::string(layer->name());
      return 1;
    }
    return 0;
  }
  if (layer->hasType() && std::string_view(layer->type()) == "OVERLAP") {
    static_cast<LefContext *>(data)->tech.overlap_layers.insert(layer->name());
    return 0;
  }
  if (context.tech.layer_types.at(layer->name()) != "ROUTING") {
    return 0;
  }
  auto &tech = static_cast<LefContext *>(data)->tech;
  if (!tech.layers.contains(layer->name())) {
    tech.routing_layers.emplace_back(layer->name());
  }
  auto &l = tech.layers[layer->name()];
  l.rules = metal_rules(layer);
  if (layer->hasThickness()) {
    l.thickness = layer->thickness();
  }
  if (layer->hasWireExtension()) {
    l.wire_extension = layer->wireExtension();
  }
  if (layer->hasWidth()) {
    l.width = layer->width();
  }
  if (layer->hasXYPitch()) {
    l.pitch_x = layer->pitchX();
    l.pitch_y = layer->pitchY();
  } else if (layer->hasPitch()) {
    l.pitch_x = l.pitch_y = layer->pitch();
  }
  // The property replaces the PITCH statement. Its text stays with the rules of
  // the layer, which report what is not understood.
  l.first_last_pitch = 0;
  if (const auto found = l.rules.properties.find("LEF58_PITCH");
      found != l.rules.properties.end()) {
    try {
      for (const auto &text : found->second) {
        for (const auto &statement : lef58_statements(text)) {
          const auto pitch = lef58_track_pitch(statement);
          l.pitch_x = pitch.x;
          l.pitch_y = pitch.y;
          l.first_last_pitch = pitch.first_last.value_or(0);
        }
      }
    } catch (const std::invalid_argument &) {
    }
  }
  if (layer->hasXYOffset()) {
    l.offset_x = layer->offsetX();
    l.offset_y = layer->offsetY();
    l.has_offset = true;
  } else if (layer->hasOffset()) {
    l.offset_x = l.offset_y = layer->offset();
    l.has_offset = true;
  }
  if (layer->hasResistance()) {
    l.resistance = layer->resistance();
  }
  if (layer->hasCapacitance()) {
    l.capacitance = layer->capacitance();
  }
  if (layer->hasEdgeCap()) {
    l.edge_cap = layer->edgeCap();
  }
  if (layer->hasDirection()) {
    l.direction = layer->direction();
  }
  return 0;
}
int macro_begin_cb(lefrCallbackType_e, const char *name, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  c.macro = name;
  c.skip_macro = !c.file_macros.insert(name).second;
  if (c.skip_macro) {
    return 0;
  }
  if (c.tech.macros.contains(name)) {
    c.error = "duplicate LEF macro: " + c.macro;
    return 1;
  }
  c.tech.macros.emplace(name, Macro{});
  return 0;
}
int macro_cb(lefrCallbackType_e, lefiMacro *macro, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  if (c.skip_macro) {
    return 0;
  }
  auto &m = c.tech.macros.at(c.macro);
  m.has_size = macro->hasSize();
  if (m.has_size) {
    m.width = macro->sizeX();
    m.height = macro->sizeY();
  }
  m.origin_x = macro->originX();
  m.origin_y = macro->originY();
  if (macro->hasSiteName()) {
    m.site = macro->siteName();
  }
  if (macro->hasClass()) {
    m.klass = macro->macroClass();
  }
  if (macro->hasEEQ()) {
    m.eeq = macro->EEQ();
  }
  if (macro->hasLEQ()) {
    m.leq = macro->LEQ();
  }
  for (int i = 0; i < macro->numProperties(); ++i) {
    const auto &prop = m.properties.emplace_back(
        macro->propName(i), macro->propValue(i), macro->propType(i));
    if (prop.name == "LEF58_CLASS") {
      auto value = prop.value;
      const auto terminator = value.find(';');
      if (terminator == value.npos ||
          value.find_first_not_of(" \t\n\r", terminator + 1) != value.npos) {
        continue;
      }
      std::istringstream words(value.substr(0, terminator));
      std::string keyword, klass, subtype, extra;
      static const std::map<std::string, std::set<std::string>> types{
          {"CORE",
           {"", "FEEDTHRU", "TIEHIGH", "TIELOW", "SPACER", "ANTENNACELL",
            "WELLTAP"}},
          {"BLOCK", {"", "BLACKBOX", "SOFT"}},
          {"COVER", {"", "BUMP"}},
          {"RING", {""}},
          {"PAD",
           {"", "INPUT", "OUTPUT", "INOUT", "POWER", "SPACER", "AREAIO"}},
          {"ENDCAP",
           {"BOTTOMEDGE", "TOPEDGE", "RIGHTEDGE", "LEFTEDGE", "RIGHTBOTTOMEDGE",
            "LEFTBOTTOMEDGE", "RIGHTTOPEDGE", "LEFTTOPEDGE",
            "RIGHTBOTTOMCORNER", "LEFTBOTTOMCORNER", "RIGHTTOPCORNER",
            "LEFTTOPCORNER", "PRE", "POST", "TOPLEFT", "TOPRIGHT", "BOTTOMLEFT",
            "BOTTOMRIGHT"}}};
      if (words >> keyword >> klass && keyword == "CLASS" &&
          types.contains(klass)) {
        words >> subtype;
        if (!(words >> extra) && types.at(klass).contains(subtype)) {
          if (!m.base_class) {
            m.base_class = m.klass;
          }
          m.klass = subtype.empty() ? klass : klass + " " + subtype;
        }
      }
    }
  }
  m.fixed_mask = c.fixed_mask || macro->isFixedMask();
  m.symmetry_x = macro->hasXSymmetry();
  m.symmetry_y = macro->hasYSymmetry();
  m.symmetry_r90 = macro->has90Symmetry();
  return 0;
}
// Scan between consecutive vertex ordinates. Manhattan polygons decompose
// exactly, including concavities. For a diagonal edge, enclose each one-DBU
// horizontal strip so integer occupancy never opens space inside the polygon.
std::vector<Rect> polygon_rectangles(int n, const double *x, const double *y,
                                     int64_t dbu, bool require_dbu,
                                     std::vector<Rect> *fringe) {
  if (n < 3 || dbu <= 0) {
    throw std::invalid_argument("invalid LEF polygon");
  }
  std::set<double> levels;
  for (int i = 0, j = n - 1; i < n; j = i++) {
    if (!std::isfinite(x[i]) || !std::isfinite(y[i]) ||
        (require_dbu &&
         (!rounded_dbu(x[i] * dbu, 1e-6) || !rounded_dbu(y[i] * dbu, 1e-6)))) {
      throw std::invalid_argument("invalid LEF polygon coordinate");
    }
    levels.insert(y[i]);
    if (x[i] != x[j] && y[i] != y[j]) {
      if (!rounded_dbu(x[i] * dbu, INFINITY) ||
          !rounded_dbu(y[i] * dbu, INFINITY) ||
          !rounded_dbu(x[j] * dbu, INFINITY) ||
          !rounded_dbu(y[j] * dbu, INFINITY)) {
        throw std::invalid_argument("LEF polygon exceeds the DBU range");
      }
      if (std::abs(y[i] - y[j]) * dbu > max_geometry_pieces) {
        throw std::invalid_argument("oversized diagonal obstruction");
      }
      const auto step = std::max<int64_t>(
          1, std::ceil(std::abs(y[i] - y[j]) * dbu / max_diagonal_strips));
      for (int64_t k =
               static_cast<int64_t>(std::floor(std::min(y[i], y[j]) * dbu)) +
               step;
           k < std::max(y[i], y[j]) * dbu - 1e-9; k += step) {
        levels.insert(double(k) / dbu);
        if (levels.size() > max_geometry_pieces) {
          throw std::invalid_argument("oversized LEF polygon");
        }
      }
    }
  }
  std::vector<Rect> result;
  if (levels.size() < 2) {
    throw std::invalid_argument("empty LEF polygon");
  }
  // Exact pieces of the slab below, by x interval: a piece with the same
  // interval continues it. Vertices elsewhere in the polygon then do not cut
  // every piece at their level (a memory macro's obstruction has thousands).
  std::map<std::pair<double, double>, size_t> below;
  for (auto next = std::next(levels.begin()); next != levels.end(); ++next) {
    const double lo = *std::prev(next), hi = *next, mid = (lo + hi) / 2;
    std::map<std::pair<double, double>, size_t> exact;
    std::vector<std::pair<double, double>> edges;
    for (int i = 0, j = n - 1; i < n; j = i++) {
      if (mid <= std::min(y[i], y[j]) || mid >= std::max(y[i], y[j])) {
        continue;
      }
      const auto at = [&](double v) {
        return x[i] + (v - y[i]) * (x[j] - x[i]) / (y[j] - y[i]);
      };
      edges.emplace_back(at(lo), at(hi));
    }
    std::ranges::sort(edges, {},
                      [](auto edge) { return edge.first + edge.second; });
    if (edges.size() % 2) {
      throw std::invalid_argument("invalid LEF polygon edges");
    }
    for (size_t i = 0; i < edges.size(); i += 2) {
      if (result.size() >= max_geometry_pieces) {
        throw std::invalid_argument("oversized LEF polygon");
      }
      const auto [left_lo, left_hi] = edges[i];
      const auto [right_lo, right_hi] = edges[i + 1];
      if (left_lo == left_hi && right_lo == right_hi) {
        if (left_lo < right_lo) {
          if (const auto piece = below.find({left_lo, right_lo});
              piece != below.end()) {
            result[piece->second].yh = hi;
            exact.emplace(piece->first, piece->second);
          } else {
            exact.emplace(std::pair{left_lo, right_lo}, result.size());
            result.push_back({left_lo, lo, right_lo, hi});
          }
        }
        continue;
      }
      const auto down = [dbu](double v) {
        return std::floor(v * dbu + 1e-9) / dbu;
      };
      const auto up = [dbu](double v) {
        return std::ceil(v * dbu - 1e-9) / dbu;
      };
      const Rect outer{down(std::min(left_lo, left_hi)), lo,
                       up(std::max(right_lo, right_hi)), hi};
      if (!fringe) {
        result.push_back(outer);
        continue;
      }
      if (fringe->size() + 2 > max_geometry_pieces) {
        throw std::invalid_argument("oversized polygon fringe");
      }
      const Rect inner{up(std::max(left_lo, left_hi)), lo,
                       down(std::min(right_lo, right_hi)), hi};
      if (inner.empty()) {
        fringe->push_back(outer);
        continue;
      }
      result.push_back(inner);
      if (outer.xl < inner.xl) {
        fringe->push_back({outer.xl, lo, inner.xl, hi});
      }
      if (inner.xh < outer.xh) {
        fringe->push_back({inner.xh, lo, outer.xh, hi});
      }
    }
    below = std::move(exact);
  }
  return result;
}
template <typename G>
std::vector<Rect> path_rectangles(const G &path, double width) {
  if (!(width > 0) || path.numPoints < 1) {
    throw std::invalid_argument("invalid LEF path width or points");
  }
  std::vector<Rect> result;
  for (int i = path.numPoints == 1 ? 0 : 1; i < path.numPoints; ++i) {
    const auto j = std::max(0, i - 1);
    if (path.x[i] != path.x[j] && path.y[i] != path.y[j]) {
      throw std::invalid_argument("non-Manhattan LEF path");
    }
    const Rect segment{
        std::min(path.x[i], path.x[j]), std::min(path.y[i], path.y[j]),
        std::max(path.x[i], path.x[j]), std::max(path.y[i], path.y[j])};
    result.push_back(segment.expanded(width / 2));
  }
  return result;
}
template <typename G, typename F>
void geometry_offsets(const G &source, size_t remaining, F visit) {
  int cols = 1, rows = 1;
  double dx = 0, dy = 0;
  if constexpr (requires { source.xStart; }) {
    const double nx = source.xStart, ny = source.yStart;
    dx = source.xStep;
    dy = source.yStep;
    if (nx < 1 || ny < 1 || nx != std::floor(nx) || ny != std::floor(ny) ||
        nx > INT_MAX || ny > INT_MAX || !std::isfinite(dx) ||
        !std::isfinite(dy)) {
      throw std::invalid_argument("invalid geometry iteration");
    }
    // Coincident copies have identical geometry and qualifiers.
    cols = dx == 0 ? 1 : static_cast<int>(nx);
    rows = dy == 0 ? 1 : static_cast<int>(ny);
  }
  if (int64_t(cols) * rows > static_cast<int64_t>(remaining)) {
    throw std::invalid_argument("oversized geometry array");
  }
  for (int row = 0; row < rows; ++row) {
    for (int col = 0; col < cols; ++col) {
      visit(col * dx, row * dy);
    }
  }
}
template <typename G>
void append_geometry(std::vector<Shape> &shapes, const Shape &shape,
                     const G &source) {
  geometry_offsets(
      source, max_geometry_pieces - shapes.size(), [&](double dx, double dy) {
        shapes.push_back({shape.layer, shape.rect.translated(dx, dy),
                          shape.obstruction_rule});
      });
}
int read_macro_geometry(LefContext &c, const lefiGeometries &geom,
                        const char *pin_name) {
  if (c.skip_macro) {
    return 0;
  }
  auto &macro = c.tech.macros.at(c.macro);
  auto &shapes = pin_name ? macro.pins.at(pin_name).shapes : macro.obstructions;
  std::string layer;
  Obstruction_rule rule;
  double width = 0;
  try {
    for (int i = 0; i < geom.numItems(); ++i) {
      const auto item = geom.itemType(i);
      if (item == lefiGeomLayerE) {
        layer = geom.getLayer(i);
        rule = {};
        width = c.tech.layers.contains(layer) ? c.tech.layers.at(layer).width
                : c.tech.cut_layers.contains(layer)
                    ? c.tech.cut_layers.at(layer).width
                : c.tech.implant_layers.contains(layer)
                    ? c.tech.implant_layers.at(layer).width
                    : 0.;
        continue;
      }
      if (item == lefiGeomWidthE) {
        width = geom.getWidth(i);
        continue;
      }
      if (item == lefiGeomLayerExceptPgNetE) {
        rule.except_pg_net = !pin_name;
        continue;
      }
      if (item == lefiGeomLayerMinSpacingE || item == lefiGeomLayerRuleWidthE) {
        const bool spacing = item == lefiGeomLayerMinSpacingE;
        const double v =
            spacing ? geom.getLayerMinSpacing(i) : geom.getLayerRuleWidth(i);
        if (layer.empty() || rule.kind != Obstruction_rule::layer_default ||
            !std::isfinite(v) || v < 0) {
          throw std::invalid_argument("invalid LEF layer rule");
        }
        rule.kind = spacing ? Obstruction_rule::spacing
                            : Obstruction_rule::design_rule_width;
        rule.pin_rule = pin_name != nullptr;
        rule.microns = v;
        continue;
      }
      const auto append = [&](const auto &g, const Shape &shape) {
        if (shape.layer.empty() || shape.rect.empty()) {
          throw std::invalid_argument("empty layer or geometry");
        }
        if (!pin_name) {
          macro.blocked_layers.insert(shape.layer);
        }
        append_geometry(shapes, shape, g);
      };
      const auto shape_rule = [&](int mask) {
        auto qualified = rule;
        qualified.mask = mask;
        return qualified;
      };
      const auto draw = [&](const auto &g, const std::vector<Rect> &rects) {
        const auto qualified = shape_rule(g.colorMask);
        for (const auto &box : rects) {
          append(g, {layer, box, qualified});
        }
      };
      const auto rect = [&](const auto &g) {
        // LEF gives two opposite corners; either diagonal describes the same
        // rectangle.
        const Shape shape{layer,
                          {std::min(g.xl, g.xh), std::min(g.yl, g.yh),
                           std::max(g.xl, g.xh), std::max(g.yl, g.yh)},
                          shape_rule(g.colorMask)};
        if ((g.xl == g.xh || g.yl == g.yh) && !layer.empty()) {
          const auto begin = shapes.size();
          append_geometry(shapes, shape, g);
          if (!pin_name) {
            macro.blocked_layers.insert(layer);
            for (size_t k = begin; k < shapes.size(); ++k) {
              auto &r = shapes[k].rect;
              macro.line_obstructions.emplace(k, r);
              if (r.xl == r.xh) {
                r.xl -= 1. / c.tech.dbu;
                r.xh += 1. / c.tech.dbu;
              }
              if (r.yl == r.yh) {
                r.yl -= 1. / c.tech.dbu;
                r.yh += 1. / c.tech.dbu;
              }
            }
          }
        } else {
          append(g, shape);
        }
      };
      const auto path = [&](const auto &g) {
        draw(g, path_rectangles(g, width));
      };
      const auto poly = [&](const auto &g) {
        if (manhattan_polygon(g.numPoints, g.x, g.y)) {
          draw(g, polygon_rectangles(g.numPoints, g.x, g.y, c.tech.dbu,
                                     !pin_name));
          return;
        }
        if (layer.empty()) {
          throw std::invalid_argument("LEF polygon without layer");
        }
        std::vector<Rect> fringe;
        auto pieces =
            polygon_rectangles(g.numPoints, g.x, g.y, c.tech.dbu, !pin_name,
                               pin_name ? &fringe : nullptr);
        if (pieces.empty()) {
          // A sub-DBU pin has no rectangular landing. Keep its location for
          // placement.
          if (!pin_name || fringe.empty()) {
            throw std::invalid_argument("empty LEF polygon");
          }
          pieces.push_back({g.x[0], g.y[0], g.x[0], g.y[0]});
        }
        const auto qualified = shape_rule(g.colorMask);
        auto &projections = pin_name ? macro.pins.at(pin_name).polygons
                                     : macro.obstruction_polygons;
        size_t copies = (max_geometry_pieces - shapes.size()) / pieces.size();
        if (!fringe.empty()) {
          copies = std::min(copies,
                            (max_geometry_pieces - macro.obstructions.size()) /
                                fringe.size());
        }
        geometry_offsets(g, copies, [&](double dx, double dy) {
          auto &vertices =
              projections
                  .emplace(shapes.size(), Polygon_projection{pieces.size(), {}})
                  .first->second.vertices;
          for (int k = 0; k < g.numPoints; ++k) {
            vertices.emplace_back(g.x[k] + dx, g.y[k] + dy);
          }
          for (const auto &piece : pieces) {
            shapes.push_back({layer, piece.translated(dx, dy), qualified});
          }
          if (!pin_name || !fringe.empty()) {
            macro.blocked_layers.insert(layer);
          }
          if (!fringe.empty()) {
            macro.obstruction_polygons.emplace(
                macro.obstructions.size(),
                Polygon_projection{fringe.size(), {}});
            for (const auto &piece : fringe) {
              macro.obstructions.push_back(
                  {layer, piece.translated(dx, dy), qualified});
            }
          }
        });
      };
      const auto via = [&](const auto &g) {
        const auto it = c.tech.vias.find(g.name);
        if (it == c.tech.vias.end() ||
            std::ranges::any_of(
                it->second.unsupported, [&](const auto &feature) {
                  return pin_name || feature != "diagonal VIA POLYGON";
                })) {
          throw std::invalid_argument("unknown or unsupported via " +
                                      std::string(g.name));
        }
        std::vector<std::string> metals;
        for (const auto &metal : c.tech.routing_layers) {
          if (std::ranges::any_of(it->second.shapes, [&](const auto &sh) {
                return sh.layer == metal;
              })) {
            metals.push_back(metal);
          }
        }
        std::map<std::string, const Shape *> first;
        for (const auto &shape : it->second.shapes) {
          auto &base = first[shape.layer];
          if (!base || std::tie(shape.rect.yl, shape.rect.xl) <
                           std::tie(base->rect.yl, base->rect.xl)) {
            base = &shape;
          }
        }
        for (auto shape : it->second.shapes) {
          shape.rect = shape.rect.translated(g.x, g.y);
          const int mask = c.tech.cut_layers.contains(shape.layer)
                               ? g.cutMaskNum
                           : !metals.empty() && metals.back() == shape.layer
                               ? g.topMaskNum
                               : g.bottomMaskNum;
          const auto original = shape.obstruction_rule.mask;
          const auto base = first.at(shape.layer)->obstruction_rule.mask;
          const auto colors = c.tech.layer_masks.contains(shape.layer)
                                  ? c.tech.layer_masks.at(shape.layer)
                                  : 1;
          if (mask > colors) {
            throw std::invalid_argument("VIA mask exceeds layer mask count");
          }
          shape.obstruction_rule.mask =
              c.tech.cut_layers.contains(shape.layer) && mask && original &&
                      base
                  ? 1 + (int64_t(original) - base + mask - 1 + colors) % colors
                  : mask;
          append(g, shape);
        }
      };
      switch (item) {
      case lefiGeomRectE:
        rect(*geom.getRect(i));
        break;
      case lefiGeomRectIterE:
        rect(*geom.getRectIter(i));
        break;
      case lefiGeomPathE:
        path(*geom.getPath(i));
        break;
      case lefiGeomPathIterE:
        path(*geom.getPathIter(i));
        break;
      case lefiGeomPolygonE:
        poly(*geom.getPolygon(i));
        break;
      case lefiGeomPolygonIterE:
        poly(*geom.getPolygonIter(i));
        break;
      case lefiGeomViaE:
        via(*geom.getVia(i));
        break;
      case lefiGeomViaIterE:
        via(*geom.getViaIter(i));
        break;
      case lefiGeomClassE:
        if (pin_name) {
          macro.pins.at(pin_name).ports.back().klass = geom.getClass(i);
        }
        break;
      default:
        throw std::invalid_argument("unknown LEF geometry");
      }
    }
  } catch (const std::exception &e) {
    c.error = c.macro + (pin_name ? "/" + std::string(pin_name) : "/OBS") +
              "/" + layer + ": " + e.what();
    return 1;
  }
  return 0;
}
int obstruction_cb(lefrCallbackType_e, lefiObstruction *obs,
                   lefiUserData data) {
  return read_macro_geometry(*static_cast<LefContext *>(data),
                             *obs->geometries(), nullptr);
}
int pin_cb(lefrCallbackType_e, lefiPin *pin, lefiUserData data) {
  auto &c = *static_cast<LefContext *>(data);
  if (c.skip_macro) {
    return 0;
  }
  auto &p = c.tech.macros.at(c.macro).pins[pin->name()];
  if (pin->hasDirection()) {
    p.direction = pin->direction();
    if (p.direction == "OUTPUT TRISTATE") {
      // A tristate output still drives its net. Keep the direction comparable
      // with "OUTPUT".
      p.direction = "OUTPUT";
      p.tristate = true;
    }
  }
  if (pin->hasUse()) {
    p.use = pin->use();
  }
  if (pin->hasShape()) {
    p.shape = pin->shape();
  }
  const auto read_antenna = [&](const auto &model, auto count, auto value,
                                auto layer, const char *keyword,
                                const std::string &oxide) {
    for (int i = 0; i < (model.*count)(); ++i) {
      const char *name = (model.*layer)(i);
      p.antenna[oxide].push_back(
          {keyword, name ? name : "", (model.*value)(i)});
    }
  };
  read_antenna(*pin, &lefiPin::numAntennaPartialMetalArea,
               &lefiPin::antennaPartialMetalArea,
               &lefiPin::antennaPartialMetalAreaLayer,
               "ANTENNAPARTIALMETALAREA", "");
  read_antenna(*pin, &lefiPin::numAntennaPartialMetalSideArea,
               &lefiPin::antennaPartialMetalSideArea,
               &lefiPin::antennaPartialMetalSideAreaLayer,
               "ANTENNAPARTIALMETALSIDEAREA", "");
  read_antenna(
      *pin, &lefiPin::numAntennaPartialCutArea, &lefiPin::antennaPartialCutArea,
      &lefiPin::antennaPartialCutAreaLayer, "ANTENNAPARTIALCUTAREA", "");
  read_antenna(*pin, &lefiPin::numAntennaDiffArea, &lefiPin::antennaDiffArea,
               &lefiPin::antennaDiffAreaLayer, "ANTENNADIFFAREA", "");
  for (int i = 0; i < pin->numAntennaModel(); ++i) {
    const auto &model = *pin->antennaModel(i);
    const std::string oxide = model.antennaOxide();
    read_antenna(model, &lefiPinAntennaModel::numAntennaGateArea,
                 &lefiPinAntennaModel::antennaGateArea,
                 &lefiPinAntennaModel::antennaGateAreaLayer, "ANTENNAGATEAREA",
                 oxide);
    read_antenna(model, &lefiPinAntennaModel::numAntennaMaxAreaCar,
                 &lefiPinAntennaModel::antennaMaxAreaCar,
                 &lefiPinAntennaModel::antennaMaxAreaCarLayer,
                 "ANTENNAMAXAREACAR", oxide);
    read_antenna(model, &lefiPinAntennaModel::numAntennaMaxSideAreaCar,
                 &lefiPinAntennaModel::antennaMaxSideAreaCar,
                 &lefiPinAntennaModel::antennaMaxSideAreaCarLayer,
                 "ANTENNAMAXSIDEAREACAR", oxide);
    read_antenna(model, &lefiPinAntennaModel::numAntennaMaxCutCar,
                 &lefiPinAntennaModel::antennaMaxCutCar,
                 &lefiPinAntennaModel::antennaMaxCutCarLayer,
                 "ANTENNAMAXCUTCAR", oxide);
  }
  for (int i = 0; i < pin->numProperties(); ++i) {
    if (std::string_view(pin->propName(i)) == "LEF58_MUSTJOINALLPORTS") {
      std::istringstream value(pin->propValue(i));
      std::string keyword;
      value >> keyword;
      p.must_join_all_ports =
          keyword == "MUSTJOINALLPORTS" || keyword == "MUSTJOINALLPORTS;";
    }
  }
  for (int port = 0; port < pin->numPorts(); ++port) {
    const auto first = p.shapes.size();
    p.ports.push_back({first, {}});
    if (read_macro_geometry(c, *pin->port(port), pin->name())) {
      return 1;
    }
    if (p.shapes.size() == first) {
      // A PORT without geometry offers no connection. It must not become a
      // required MUSTJOINALLPORTS endpoint.
      p.ports.pop_back();
    }
  }
  return 0;
}
// Some DEF writers put interleaved grids in a quoted design property.
// Keep them separate until we know which grids have native TRACKS records.
struct Def_tracks {
  std::vector<Track> declared, properties;

  bool read_property(const defiProp &prop) {
    if (std::strcmp(prop.propType(), "design") != 0 ||
        std::strcmp(prop.propName(), "TRACKPROPERTIES") != 0 ||
        prop.dataType() != 'Q') {
      return true;
    }
    std::istringstream records(prop.string());
    for (std::string record; std::getline(records, record, ';');) {
      std::istringstream in(record);
      std::string keyword, repeat, step, layer;
      if (!(in >> keyword)) {
        continue;
      }
      Track t;
      if (keyword != "TRACKS" ||
          !(in >> t.axis >> t.start >> repeat >> t.count >> step >> t.step >>
            layer >> t.layer) ||
          (t.axis != "X" && t.axis != "Y") || repeat != "DO" ||
          step != "STEP" || layer != "LAYER" || !t.supported()) {
        return false;
      }
      // WIDTH describes the wire. Track stores only the grid, as in DEF.
      if (in >> keyword) {
        int64_t width;
        if (keyword != "WIDTH" || !(in >> width) || width <= 0 ||
            (in >> keyword)) {
          return false;
        }
      }
      properties.push_back(std::move(t));
    }
    return true;
  }

  std::vector<Track> finish() {
    const auto native = declared.size();
    for (auto &t : properties) {
      if (std::none_of(declared.begin(), declared.begin() + native,
                       [&](const Track &entry) {
                         return entry.axis == t.axis && entry.layer == t.layer;
                       })) {
        declared.push_back(std::move(t));
      }
    }
    // A repeated record gives the same tracks again, not more of them.
    std::vector<Track> distinct;
    for (auto &t : declared) {
      if (std::ranges::find(distinct, t) == distinct.end()) {
        distinct.push_back(std::move(t));
      }
    }
    return distinct;
  }
};

template <typename Context> void register_tracks() {
  defrSetTrackCbk([](defrCallbackType_e, defiTrack *track, defiUserData data) {
    auto &tracks = static_cast<Context *>(data)->tracks.declared;
    for (int i = 0; i < track->numLayers(); ++i) {
      tracks.push_back({track->macro(), track->layer(i),
                        std::llround(track->x()), std::llround(track->xNum()),
                        std::llround(track->xStep()), track->firstTrackMask(),
                        track->sameMask() != 0});
    }
    return 0;
  });
  defrSetPropCbk([](defrCallbackType_e, defiProp *prop, defiUserData data) {
    auto &c = *static_cast<Context *>(data);
    if (!c.tracks.read_property(*prop)) {
      c.error = "invalid DEF DESIGN TRACKPROPERTIES track pattern";
      return 1;
    }
    return 0;
  });
}

// The wires of one net, in the order in which the parser hands them over. The
// power grid is most of a frame, and a flow holds several frames with the same
// one: while the wires are those of the known net they are only counted, and
// the net then shares the known list.
class Wire_reader {
public:
  explicit Wire_reader(const Shared_list<Wire> *known = nullptr) : known_(known) {}
  // The next paths belong to a new wire; the parser holds `paths` of them.
  void start(std::string type, size_t paths) {
    if (known_ && whole_wires() && wires_ < known_->size() && (*known_)[wires_].type == type) {
      ++wires_;
      paths_ = 0;
      return;
    }
    keep();
    own_.push_back({std::move(type), {}});
    own_.back().paths.reserve(paths);
  }
  void add(const Route_path &path) {
    if (known_) {
      const auto &wire = (*known_)[wires_ - 1].paths;
      if (paths_ < wire.size() && wire[paths_] == path) {
        ++paths_;
        return;
      }
      keep();
    }
    own_.back().paths.push_back(path);
  }
  Shared_list<Wire> finish() {
    if (known_ && whole_wires() && wires_ == known_->size()) {
      return *known_;
    }
    keep();
    for (auto &wire : own_) {
      wire.paths.shrink_to_fit();
    }
    return std::move(own_);
  }

private:
  bool whole_wires() const { return !wires_ || paths_ == (*known_)[wires_ - 1].paths.size(); }
  // The net differs from the known one: store what was only counted.
  void keep() {
    if (!known_) {
      return;
    }
    if (wires_) {
      const auto last = known_->begin() + (wires_ - 1);
      own_.assign(known_->begin(), last);
      own_.push_back({
          last->type, {last->paths.begin(), last->paths.begin() + paths_}
      });
    }
    known_ = nullptr;
  }
  const Shared_list<Wire> *known_;
  size_t wires_ = 0;  // read so far as in the known net, and the paths of the
  size_t paths_ = 0;  // last one of them
  std::vector<Wire> own_;
};
struct DefContext {
  Def_tracks tracks;
  Floorplan fp;
  std::string error;
  bool snapshot = false;
  const Floorplan *known = nullptr;          // where nets may find their wires
  std::optional<Wire_reader> special_wires;  // of the special net being read
  bool open_wire = false;                    // more paths of its last wire can follow
  Route_path path;                           // the one being read
};
int def_units_cb(defrCallbackType_e, double units, defiUserData data) {
  static_cast<DefContext *>(data)->fp.dbu = std::llround(units);
  return 0;
}
int def_design_cb(defrCallbackType_e, const char *name, defiUserData data) {
  static_cast<DefContext *>(data)->fp.design = name;
  return 0;
}
int die_cb(defrCallbackType_e, defiBox *box, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  if (box->getPoint().numPoints != 2 && box->getPoint().numPoints != 4) {
    c.error = "only rectangular DEF DIEAREA is supported";
    return 1;
  }
  auto points = box->getPoint();
  c.fp.die = {static_cast<double>(box->xl()), static_cast<double>(box->yl()),
              static_cast<double>(box->xh()), static_cast<double>(box->yh())};
  for (int i = 0; i < points.numPoints; ++i) {
    if ((points.x[i] != c.fp.die.xl && points.x[i] != c.fp.die.xh) ||
        (points.y[i] != c.fp.die.yl && points.y[i] != c.fp.die.yh)) {
      c.error = "nonrectangular DEF DIEAREA is unsupported";
      return 1;
    }
  }
  return 0;
}
int row_cb(defrCallbackType_e, defiRow *row, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  if (!row->hasDoStep() || row->yNum() != 1) {
    c.error = "DEF ROW must use DO count BY 1";
    return 1;
  }
  c.fp.rows.push_back({row->name(), row->macro(), std::llround(row->x()),
                       std::llround(row->y()), std::llround(row->xNum()),
                       std::llround(row->xStep()),
                       parse_orientation(row->orientStr())});
  return 0;
}
int gcell_grid_cb(defrCallbackType_e, defiGcellGrid *grid, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  if (grid->xNum() <= 0 || !std::isfinite(grid->xStep()) ||
      grid->xStep() <= 0 || std::round(grid->xStep()) != grid->xStep()) {
    c.error = "DEF GCELLGRID requires positive integral count/step";
    return 1;
  }
  c.fp.gcell_grid.push_back(
      {grid->macro(), grid->x(), grid->xNum(), std::llround(grid->xStep())});
  return 0;
}
// The writer escapes a bare `/` inside a name, since `/` is the DIVIDERCHAR.
// Undo exactly that pair on reading, so a name with `/` (a flattened netlist
// has them) reads back as it was written. Every other escape is retained.
std::string plain_divider(const char *text) {
  std::string out;
  out.reserve(std::strlen(text));
  for (const char *p = text; *p; ++p) {
    if (p[0] == '\\' && p[1] != 0) {
      if (p[1] != '/') {
        out += '\\';
      }
      out += *++p;
      continue;
    }
    out += *p;
  }
  return out;
}
// plain_divider as a name: text without an escape is interned as it is, with no
// intermediate copy.
Name plain_divider_name(const char *text) {
  return std::strchr(text, '\\') ? Name(plain_divider(text))
                                 : Name(std::string_view(text));
}
int component_cb(defrCallbackType_e, defiComponent *component,
                 defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  Ann_place p;
  // The parser reuses the component and resets only its status when
  // placement is omitted. Plain UNPLACED has no location either, but
  // older DEF versions allow an explicit pose with UNPLACED.
  if (component->placementStatus() && component->placementOrient() >= 0) {
    p.x = component->placementX();
    p.y = component->placementY();
    p.orientation = parse_orientation(component->placementOrientStr());
  }
  p.status = component->isFixed() || component->isCover() ? Status::FIXED
             : component->isPlaced()                      ? Status::PLACED
                                                          : Status::UNPLACED;
  c.fp.components.push_back(
      {plain_divider_name(component->id()), component->name(), p});
  return 0;
}
int terminal_cb(defrCallbackType_e, defiPin *pin, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  Terminal p;
  p.name = plain_divider(pin->pinName());
  p.net = plain_divider(pin->netName());
  if (pin->hasDirection()) {
    p.direction = pin->direction();
  }
  if (pin->hasUse()) {
    p.use = pin->use();
  }
  const auto placement = [&](const auto *item) {
    if (item->hasPlacement()) {
      p.x = item->placementX();
      p.y = item->placementY();
      p.orientation = parse_orientation(item->orientStr());
      p.status = item->isFixed() || item->isCover() ? Status::FIXED
                 : item->isPlaced()                 ? Status::PLACED
                                                    : Status::UNPLACED;
    }
  };
  const auto shapes = [&](const auto *item) {
    for (int i = 0; i < item->numLayer(); ++i) {
      int xl, yl, xh, yh;
      item->bounds(i, &xl, &yl, &xh, &yh);
      p.shapes.push_back(
          {item->layer(i), {double(xl), double(yl), double(xh), double(yh)}});
    }
  };
  placement(pin);
  shapes(pin);
  // The ports of a supply pin are all on its grid: one pin with all of their
  // shapes. The ports of a signal pin are alternatives, which the model lacks.
  const bool supply = p.use == "POWER" || p.use == "GROUND";
  if ((pin->numPorts() > 1 && !supply) ||
      (pin->numPorts() && pin->numLayer())) {
    c.error = "DEF PIN with multiple ports or mixed direct/PORT geometry is "
              "unsupported";
    return 1;
  }
  for (int i = 0; i < pin->numPorts(); ++i) {
    const auto *port = pin->pinPort(i);
    if (port->numPolygons() || port->numVias()) {
      c.error = "DEF PIN PORT requires rectangular LAYER shapes";
      return 1;
    }
    // OpenROAD writes one PORT per ordinary IO. Its placement and rectangles
    // have the same representation as direct PIN geometry in our model.
    if (pin->numPorts() == 1) {
      placement(port);
      shapes(port);
      break;
    }
    // Each port has a placement of its own. The first one places the pin, and
    // the other shapes move to its frame.
    if (!port->hasPlacement()) {
      c.error = "DEF PIN with multiple ports needs a placement for each port";
      return 1;
    }
    if (i == 0) {
      placement(port);
      p.orientation = Orientation::N;
    }
    const auto first = p.shapes.size();
    shapes(port);
    for (auto s = first; s < p.shapes.size(); ++s) {
      auto &rect = p.shapes[s].rect;
      rect = orient_rect(rect, 0, 0, parse_orientation(port->orientStr()))
                 .translated(port->placementX() - p.x, port->placementY() - p.y);
    }
  }
  c.fp.terminals.push_back(std::move(p));
  return 0;
}
int nondefault_cb(defrCallbackType_e, defiNonDefault *source,
                  defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  if ((!c.snapshot && source->hasHardspacing()) || source->numProps() ||
      source->numVias() || source->numViaRules() || source->numMinCuts() ||
      !source->numLayers() || c.fp.nondefault_rules.contains(source->name())) {
    c.error = "unsupported or duplicate DEF nondefault rule";
    return 1;
  }
  std::map<std::string, int64_t> widths;
  Snapshot_ndr::Spacing spacing{source->hasHardspacing() != 0, {}};
  for (int i = 0; i < source->numLayers(); ++i) {
    if (source->hasLayerDiagWidth(i) ||
        (source->hasLayerSpacing(i) &&
         (!c.snapshot || source->layerSpacingVal(i) < 0)) ||
        source->hasLayerWireExt(i) || source->layerWidthVal(i) <= 0 ||
        !widths.emplace(source->layerName(i), source->layerWidthVal(i))
             .second) {
      c.error = "unsupported DEF nondefault layer rule";
      return 1;
    }
    if (source->hasLayerSpacing(i)) {
      spacing.layers.emplace(source->layerName(i), source->layerSpacingVal(i));
    }
  }
  if (spacing.hard || !spacing.layers.empty()) {
    c.fp.snapshot_ndr.spacing.emplace(source->name(), std::move(spacing));
  }
  c.fp.nondefault_rules.emplace(source->name(), std::move(widths));
  return 0;
}
// Never silently drop a route feature: doing so could open a FIXED net or
// erase a power-grid obstruction while leaving the handoff apparently valid.
bool supported_routing(DefContext &c, const defiNet &net, bool special) {
  if (!net.hasSubnets() && (!net.hasNonDefaultRule() || (c.snapshot && !special)) && !net.numPolygons() && (special || !net.numRectangles())
      && !net.numShields() && !net.numNoShields() && !net.numPaths()) {
    return true;
  }
  c.error = "unsupported DEF routing geometry on net " + plain_divider_name(net.name());
  return false;
}
// Reads one path into c.path. False: c.error says why it can't be read.
bool read_path(DefContext &c, const defiNet &net, defiPath &source) {
  auto &path = c.path;
  path.layer.clear();
  path.width.reset();
  path.shape.clear();
  path.steps.clear();
  path.taper_rule.clear();
  path.taper = false;
  source.initTraverse();
  for (int token = source.next(); token != DEFIPATH_DONE; token = source.next()) {
    switch (token) {
      case DEFIPATH_TAPER:
        if (!c.snapshot || !net.hasNonDefaultRule()) {
          c.error = "DEF path TAPER needs a snapshot net with a nondefault rule";
          return false;
        }
        path.taper = true;
        break;
      case DEFIPATH_TAPERRULE : path.taper_rule = source.getTaperRule(); break;
      case DEFIPATH_LAYER     : path.layer = source.getLayer(); break;
      case DEFIPATH_WIDTH     : path.width = source.getWidth(); break;
      case DEFIPATH_SHAPE     : path.shape = source.getShape(); break;
      case DEFIPATH_POINT     :
      case DEFIPATH_FLUSHPOINT: {
        int x, y, extension = 0;
        Route_point point;
        if (token == DEFIPATH_FLUSHPOINT) {
          source.getFlushPoint(&x, &y, &extension);
          point.extension = extension;
        } else {
          source.getPoint(&x, &y);
        }
        point.x = x;
        point.y = y;
        path.steps.emplace_back(point);
        break;
      }
      case DEFIPATH_RECT: {
        int xl, yl, xh, yh;
        source.getViaRect(&xl, &yl, &xh, &yh);
        path.steps.emplace_back(Route_rect{xl, yl, xh, yh});
        break;
      }
      case DEFIPATH_VIA: path.steps.emplace_back(Route_via{source.getVia()}); break;
      case DEFIPATH_VIAROTATION:
        if (path.steps.empty() || !std::holds_alternative<Route_via>(path.steps.back())) {
          c.error = "DEF via orientation without via on net " + plain_divider_name(net.name());
          return false;
        }
        std::get<Route_via>(path.steps.back()).orientation = parse_orientation(source.getViaRotationStr());
        break;
      default: c.error = "unsupported DEF path token " + std::to_string(token) + " on net " + plain_divider_name(net.name()); return false;
    }
  }
  return true;
}
// `continued`: the reader has the wire already, these are more of its paths.
bool read_wire(DefContext &c, const defiNet &net, defiWire &input, bool continued, Wire_reader &wires) {
  if (!continued) {
    const std::string_view type = input.wireType();
    if (type != "FIXED" && type != "ROUTED" && type != "COVER") {
      c.error = "unsupported DEF wire type on net " + plain_divider_name(net.name());
      return false;
    }
    wires.start(std::string(type), input.numPaths());
  }
  for (int i = 0; i < input.numPaths(); ++i) {
    if (!read_path(c, net, *input.path(i))) {
      return false;
    }
    wires.add(c.path);
  }
  return true;
}
// The wires of the net at the same place in the known frame, if it has this
// name.
const Shared_list<Wire> *known_wires(const DefContext &c, bool special, const std::string &name) {
  if (!c.known) {
    return nullptr;
  }
  const auto &known = special ? c.known->special_nets : c.known->nets;
  const size_t i = special ? c.fp.special_nets.size() : c.fp.nets.size();
  return i < known.size() && known[i].name == name ? &known[i].wires : nullptr;
}
// A standalone SPECIALNETS RECT has absolute coordinates. A special wire has
// flush ends, so a stripe along either axis with an integral centerline gives
// the exact same metal. Prefer the thinner stripe when both directions work.
// The parser discards the rectangles on each partial or wire callback. The
// last batch can also arrive with the completed net, without a wire.
bool special_rectangles(DefContext& c, const defiNet& net) {
  if (!net.numRectangles()) {
    return true;
  }
  if (!c.special_wires) {
    c.special_wires.emplace(known_wires(c, true, plain_divider_name(net.name())));
  }
  std::string_view previous;
  for (int i = 0; i < net.numRectangles(); ++i) {
    const std::string_view type = net.rectRouteStatus(i);
    const int64_t xl = net.xl(i), yl = net.yl(i), xh = net.xh(i), yh = net.yh(i);
    const int64_t dx = xh - xl, dy = yh - yl;
    const bool horizontal = dy % 2 == 0 && (dy <= dx || dx % 2 != 0);
    const int64_t width = horizontal ? dy : dx;
    if (net.rectMask(i) || (type != "ROUTED" && type != "FIXED" && type != "COVER") || dx <= 0 || dy <= 0 || width % 2 || width > INT_MAX) {
      c.error = "unsupported DEF special rectangle on net " + plain_divider_name(net.name());
      return false;
    }
    if (type != previous) {
      c.special_wires->start(std::string(type), 0);
      previous = type;
    }
    const int64_t x = horizontal ? xl : xl + width / 2;
    const int64_t y = horizontal ? yl + width / 2 : yl;
    c.special_wires->add({
        net.rectName(i), width, net.rectShapeType(i), {Route_point{x, y, {}}, Route_point{horizontal ? xh : x, horizontal ? y : yh, {}}},
           {},
           false
    });
  }
  return true;
}
// The parser hands over a special net wire by wire, a long wire in several
// parts, and frees each part afterwards: a second copy of a power grid would
// take as much memory as all the rest of a frame.
int special_wire_cb(defrCallbackType_e kind, defiNet *net, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  if (!supported_routing(c, *net, true) || !special_rectangles(c, *net)) {
    return 1;
  }
  if (!c.special_wires) {
    c.special_wires.emplace(known_wires(c, true, plain_divider_name(net->name())));
  }
  for (int i = 0; i < net->numWires(); ++i) {
    if (!read_wire(c, *net, *net->wire(i), c.open_wire, *c.special_wires)) {
      return 1;
    }
    c.open_wire = kind == defrSNetPartialPathCbkType;
  }
  return 0;
}
int net_cb(defrCallbackType_e kind, defiNet *net, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  const bool special = kind == defrSNetCbkType;
  Net n;
  n.name = plain_divider_name(net->name());
  if (net->hasUse()) {
    n.use = net->use();
  }
  for (int i = 0; i < net->numProps(); ++i) {
    if (std::string_view(net->propName(i)) == "LHD_TIE") {
      n.tie = net->propNumber(i) != 0 ? 1 : 0;
    }
  }
  n.connections.reserve(net->numConnections());
  for (int i = 0; i < net->numConnections(); ++i) {
    n.connections.push_back({plain_divider_name(net->instance(i)),
                             plain_divider_name(net->pin(i))});
  }
  if (!supported_routing(c, *net, special)) {
    return 1;
  }
  if (net->hasNonDefaultRule()) {
    c.fp.snapshot_ndr.net_rules.emplace(n.name.str(), net->nonDefaultRule());
  }
  if (special) {
    if (!special_rectangles(c, *net)) {
      return 1;
    }
    if (c.special_wires) {
      n.wires = c.special_wires->finish();
      c.special_wires.reset();
    }
    c.fp.special_nets.push_back(std::move(n));
    return 0;
  }
  Wire_reader wires(known_wires(c, false, n.name.str()));
  for (int i = 0; i < net->numWires(); ++i) {
    if (!read_wire(c, *net, *net->wire(i), false, wires)) {
      return 1;
    }
  }
  n.wires = wires.finish();
  c.fp.nets.push_back(std::move(n));
  return 0;
}
int via_cb(defrCallbackType_e, defiVia *source, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  Via via;
  via.name = source->name();
  if (source->numPolygons() || source->hasPattern() ||
      source->hasCutPattern()) {
    c.error = "unsupported DEF via geometry: " + via.name;
    return 1;
  }
  if (source->hasViaRule()) {
    Generated_via g;
    char *rule, *bottom, *cut, *top;
    int sx, sy, dx, dy, bx, by, tx, ty;
    source->viaRule(&rule, &sx, &sy, &bottom, &cut, &top, &dx, &dy, &bx, &by,
                    &tx, &ty);
    g.rule = rule;
    g.layers = {bottom, cut, top};
    g.cut_size = {sx, sy};
    g.cut_spacing = {dx, dy};
    g.enclosure = {bx, by, tx, ty};
    if (source->hasRowCol()) {
      source->rowCol(&sx, &sy);
      g.row_col = {sx, sy};
    }
    if (source->hasOrigin()) {
      source->origin(&sx, &sy);
      g.origin = {sx, sy};
    }
    if (source->hasOffset()) {
      source->offset(&bx, &by, &tx, &ty);
      g.offset = {bx, by, tx, ty};
    }
    via.generated = std::move(g);
  }
  for (int i = 0; i < source->numLayers(); ++i) {
    if (source->hasRectMask(i)) {
      c.error = "unsupported DEF masked via: " + via.name;
      return 1;
    }
    char *layer;
    int xl, yl, xh, yh;
    source->layer(i, &layer, &xl, &yl, &xh, &yh);
    via.shapes.push_back(
        {layer, {double(xl), double(yl), double(xh), double(yh)}});
  }
  c.fp.vias.push_back(std::move(via));
  return 0;
}
int blockage_snapshot_cb(defrCallbackType_e, defiBlockage *input,
                         defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  Blockage b;
  b.placement = input->hasPlacement();
  if (bool(input->hasLayer()) == b.placement) {
    c.error = "DEF blockage must specify exactly one of LAYER or PLACEMENT";
    return 1;
  }
  if (input->hasLayer()) {
    b.layer = input->layerName();
  }
  if (input->hasComponent()) {
    b.component = plain_divider(b.placement ? input->placementComponentName()
                                            : input->layerComponentName());
  }
  b.soft = input->hasSoft();
  b.slots = input->hasSlots();
  b.fills = input->hasFills();
  b.pushdown = input->hasPushdown();
  b.except_pg = input->hasExceptpgnet();
  if (input->hasPartial()) {
    b.partial_density = input->placementMaxDensity();
  }
  if (input->hasSpacing()) {
    b.spacing = input->minSpacing();
  }
  if (input->hasDesignRuleWidth()) {
    b.design_rule_width = input->designRuleWidth();
  }
  if (input->hasMask()) {
    b.mask = input->mask();
  }
  for (int i = 0; i < input->numRectangles(); ++i) {
    b.rectangles.push_back({double(input->xl(i)), double(input->yl(i)),
                            double(input->xh(i)), double(input->yh(i))});
  }
  for (int i = 0; i < input->numPolygons(); ++i) {
    const auto points = input->getPolygon(i);
    auto &polygon = b.polygons.emplace_back();
    for (int j = 0; j < points.numPoints; ++j) {
      polygon.emplace_back(points.x[j], points.y[j]);
    }
  }
  c.fp.snapshot_blockages.push_back(std::move(b));
  return 0;
}
int blockage_cb(defrCallbackType_e, defiBlockage *blockage, defiUserData data) {
  auto &c = *static_cast<DefContext *>(data);
  if (c.snapshot) {
    return blockage_snapshot_cb(defrBlockageCbkType, blockage, data);
  }
  if (!blockage->hasPlacement() || blockage->hasLayer() ||
      blockage->hasPartial() || blockage->hasPushdown() ||
      blockage->hasSlots() || blockage->hasFills() ||
      blockage->hasExceptpgnet() || blockage->hasSpacing() ||
      blockage->hasDesignRuleWidth() || blockage->hasMask() ||
      blockage->numPolygons() || !blockage->numRectangles()) {
    c.error = "DEF BLOCKAGES support only hard/soft rectangular PLACEMENT "
              "constraints";
    return 1;
  }
  Placement_blockage item;
  item.soft = blockage->hasSoft();
  if (blockage->hasComponent()) {
    item.component = plain_divider(blockage->placementComponentName());
  }
  for (int i = 0; i < blockage->numRectangles(); ++i) {
    const Rect rect{double(blockage->xl(i)), double(blockage->yl(i)),
                    double(blockage->xh(i)), double(blockage->yh(i))};
    if (rect.xh <= rect.xl || rect.yh <= rect.yl) {
      c.error = "DEF placement blockage needs positive rectangular area";
      return 1;
    }
    item.rectangles.push_back(rect);
  }
  c.fp.blockages.push_back(std::move(item));
  return 0;
}
void validate_blockages(const Floorplan &fp) {
  if (!fp.snapshot_ndr.net_rules.empty() || !fp.snapshot_ndr.spacing.empty()) {
    throw std::invalid_argument(
        "placement cannot consume snapshot nondefault routing constraints");
  }
  if (!fp.snapshot_blockages.empty()) {
    throw std::invalid_argument(
        "placement cannot consume read-only DEF snapshot blockages");
  }
  // The components that blockages name. A frame can have a thousand macros with
  // a blockage each among hundreds of thousands of cells.
  std::unordered_set<std::string_view> absent;
  for (const auto &blockage : fp.blockages) {
    if (!blockage.component.empty()) {
      absent.insert(blockage.component);
    }
  }
  if (!absent.empty()) {
    for (const auto &c : fp.components) {
      absent.erase(c.name.str());
    }
  }
  for (const auto &blockage : fp.blockages) {
    if (blockage.rectangles.empty()) {
      throw std::invalid_argument("placement blockage needs rectangles");
    }
    if (absent.contains(blockage.component)) {
      throw std::invalid_argument(
          "placement blockage references absent component: " +
          blockage.component);
    }
    for (const auto &r : blockage.rectangles) {
      const auto coordinate = [](double x) {
        return std::isfinite(x) && x >= INT_MIN && x <= INT_MAX &&
               std::trunc(x) == x;
      };
      if (!coordinate(r.xl) || !coordinate(r.yl) || !coordinate(r.xh) ||
          !coordinate(r.yh) || r.xh <= r.xl || r.yh <= r.yl) {
        throw std::invalid_argument(
            "placement blockage needs positive integer-DBU rectangles");
      }
    }
  }
}
bool identifier_special(unsigned char c) {
  return c <= ' ' || c == '(' || c == ')' || c == ';' || c == '+' || c == '/';
} // `/` is the DIVIDERCHAR
// A name as DEF text, written straight into the DEF stream: the writer spells
// every instance, net and pin name.
struct Def_identifier {
  const std::string &text;
};
Def_identifier identifier(const std::string &text) {
  if (text.empty()) {
    throw std::runtime_error("empty DEF identifier");
  }
  return {text};
}
std::ostream &operator<<(std::ostream &out, const Def_identifier &id) {
  // The text is already DEF-escaped (the reader retains escapes): copy `\x`
  // pairs as-is and escape only bare specials.
  const auto &text = id.text;
  size_t verbatim = 0; // the first character not written yet
  for (size_t i = 0; i < text.size(); ++i) {
    const unsigned char c = text[i];
    if (c == '\\') {
      out.write(text.data() + verbatim, std::streamsize(i - verbatim));
      // A trailing lone backslash would escape the following separator, so
      // escape it itself.
      out.put('\\').put(i + 1 < text.size() ? text[++i] : '\\');
      verbatim = i + 1;
    } else if (identifier_special(c)) {
      out.write(text.data() + verbatim, std::streamsize(i - verbatim))
          .put('\\');
      verbatim = i;
    }
  }
  return out.write(text.data() + verbatim,
                   std::streamsize(text.size() - verbatim));
}
const char *status_name(Status status) {
  return status == Status::FIXED || status == Status::LOCKED ? "FIXED"
                                                             : "PLACED";
}
void validate_wires(const Floorplan &fp, const std::vector<Net> &nets,
                    bool special) {
  for (const auto &net : nets) {
    const auto assignment = fp.snapshot_ndr.net_rules.find(net.name.str());
    if (assignment != fp.snapshot_ndr.net_rules.end() &&
        !fp.nondefault_rules.contains(assignment->second)) {
      throw std::runtime_error("undefined DEF net nondefault rule on " +
                               net.name);
    }
    for (const auto &wire : net.wires) {
      if ((wire.type != "FIXED" && wire.type != "ROUTED" &&
           wire.type != "COVER") ||
          wire.paths.empty()) {
        throw std::runtime_error("invalid DEF wire on net " + net.name);
      }
      for (const auto &path : wire.paths) {
        if (path.layer.empty() || path.steps.empty() ||
            !std::holds_alternative<Route_point>(path.steps.front()) ||
            (special && (!path.width || *path.width < 0)) ||
            (!special && path.width)) {
          throw std::runtime_error("invalid DEF path on net " + net.name);
        }
        if (path.taper && (assignment == fp.snapshot_ndr.net_rules.end() ||
                           !path.taper_rule.empty() || special)) {
          throw std::runtime_error("invalid DEF path TAPER on net " + net.name);
        }
        if (!path.taper_rule.empty() &&
            (special || !fp.nondefault_rules.contains(path.taper_rule) ||
             !fp.nondefault_rules.at(path.taper_rule).contains(path.layer))) {
          throw std::runtime_error(
              "undefined or invalid DEF path taper rule on net " + net.name);
        }
        if (!path.shape.empty() &&
            (!special ||
             (path.shape != "RING" && path.shape != "STRIPE" &&
              path.shape != "FOLLOWPIN" && path.shape != "IOWIRE" &&
              path.shape != "COREWIRE" && path.shape != "BLOCKWIRE" &&
              path.shape != "BLOCKAGEWIRE" && path.shape != "FILLWIRE" &&
              path.shape != "FILLWIREOPC" && path.shape != "DRCFILL"))) {
          throw std::runtime_error("invalid DEF wire shape on net " + net.name);
        }
        const Route_point *previous = nullptr;
        bool has_via = false;
        for (const auto &step : path.steps) {
          if (const auto *point = std::get_if<Route_point>(&step)) {
            if ((point->extension && *point->extension < 0) ||
                (previous && previous->x != point->x &&
                 previous->y != point->y) ||
                (special && *path.width == 0 && previous)) {
              throw std::runtime_error("invalid Manhattan DEF segment on net " +
                                       net.name);
            }
            previous = point;
          } else if (const auto *rect = std::get_if<Route_rect>(&step)) {
            if (special || rect->xl >= rect->xh || rect->yl >= rect->yh ||
                rect->xl < INT32_MIN || rect->yl < INT32_MIN ||
                rect->xh > INT32_MAX || rect->yh > INT32_MAX) {
              throw std::runtime_error("invalid DEF signal patch on net " +
                                       net.name);
            }
          } else if (std::get<Route_via>(step).name.empty()) {
            throw std::runtime_error("unnamed DEF route via on net " +
                                     net.name);
          } else {
            has_via = true;
          }
        }
        if (special && *path.width == 0 && !has_via) {
          throw std::runtime_error(
              "zero-width special path must contain a via on net " + net.name);
        }
      }
    }
  }
}
} // namespace
std::string orientation_name(Orientation o) {
  static constexpr const char *names[] = {"N",  "W",  "S",  "E",
                                          "FN", "FW", "FS", "FE"};
  return names[static_cast<unsigned>(o)];
}
Orientation parse_orientation(const std::string &name) {
  for (unsigned i = 0; i < 8; ++i) {
    if (orientation_name(static_cast<Orientation>(i)) == name) {
      return static_cast<Orientation>(i);
    }
  }
  if (name.empty()) {
    return Orientation::N;
  }
  throw std::runtime_error("unsupported orientation: " + name);
}
std::pair<double, double> orient_point(double x, double y, double w, double h,
                                       Orientation o) {
  switch (o) {
  case Orientation::N:
    return {x, y};
  case Orientation::S:
    return {w - x, h - y};
  case Orientation::FN:
    return {w - x, y};
  case Orientation::FS:
    return {x, h - y};
  case Orientation::W:
    return {h - y, x};
  case Orientation::E:
    return {y, w - x};
  case Orientation::FW:
    return {h - y, w - x};
  case Orientation::FE:
    return {y, x};
  }
  throw std::runtime_error("invalid orientation");
}
Rect orient_rect(const Rect &r, double w, double h, Orientation o) {
  const auto [x0, y0] = orient_point(r.xl, r.yl, w, h, o);
  const auto [x1, y1] = orient_point(r.xh, r.yh, w, h, o);
  return {std::min(x0, x1), std::min(y0, y1), std::max(x0, x1),
          std::max(y0, y1)};
}
Obstruction_rule effective_obs_rule(const Technology &tech,
                                    const Shape &shape) {
  auto rule = shape.obstruction_rule;
  if (tech.use_min_spacing_obs &&
      rule.kind == Obstruction_rule::layer_default) {
    const auto layer = tech.layers.find(shape.layer);
    if (layer != tech.layers.end() && layer->second.width > 0) {
      rule.kind = Obstruction_rule::design_rule_width;
      rule.microns =
          layer->second.rules.min_width.value_or(layer->second.width);
    }
  }
  return rule;
}
std::set<std::string> pg_obstruction_layers(const Macro &macro) {
  auto layers = macro.blocked_layers;
  layers.insert(macro.conservative_obstructions.begin(),
                macro.conservative_obstructions.end());
  // A repeated LAYER may contain both ordinary and EXCEPTPGNET geometry.
  for (const auto &shape : macro.obstructions) {
    if (shape.obstruction_rule.except_pg_net) {
      layers.erase(shape.layer);
    }
  }
  for (const auto &shape : macro.obstructions) {
    if (!shape.obstruction_rule.except_pg_net) {
      layers.insert(shape.layer);
    }
  }
  return layers;
}

Rect placed_rect(const Macro &m, const Ann_place &place, int64_t dbu,
                 const Rect &local) {
  const auto r = orient_rect(local.translated(m.origin_x, m.origin_y), m.width,
                             m.height, place.orientation);
  return {place.x + r.xl * dbu, place.y + r.yl * dbu, place.x + r.xh * dbu,
          place.y + r.yh * dbu};
}
std::pair<double, double> oriented_center(const Macro &m, const Rect &local,
                                          Orientation o) {
  return orient_point((local.xl + local.xh) / 2 + m.origin_x,
                      (local.yl + local.yh) / 2 + m.origin_y, m.width, m.height,
                      o);
}
std::optional<int64_t> rounded_dbu(double value, double tolerance) {
  const auto rounded = std::round(value);
  if (!std::isfinite(value) || std::abs(value - rounded) > tolerance ||
      rounded < std::numeric_limits<int32_t>::min() ||
      rounded > std::numeric_limits<int32_t>::max()) {
    return {};
  }
  return static_cast<int64_t>(rounded);
}
std::optional<Rect> snapped_dbu(Rect r, double tolerance) {
  for (auto *v : {&r.xl, &r.yl, &r.xh, &r.yh}) {
    if (!std::isfinite(*v) || std::abs(*v - std::round(*v)) > tolerance) {
      return {};
    }
    *v = std::round(*v);
  }
  return r;
}
std::optional<int64_t> wire_width_dbu(const Layer &layer, int64_t dbu) {
  const auto width = rounded_dbu(layer.width * dbu, 0);
  if (!width || *width <= 0 || *width % 2) {
    return {};
  }
  return width;
}
std::optional<int64_t> manufacturing_grid_dbu(const Technology &tech,
                                              int64_t dbu) {
  if (tech.manufacturing_grid == 0) {
    return 1;
  }
  const double grid = tech.manufacturing_grid * dbu;
  return grid < 1 ? std::nullopt : rounded_dbu(grid, 1e-9);
}
std::optional<int64_t> explicit_manufacturing_grid_dbu(const Technology &tech,
                                                       int64_t dbu) {
  return tech.manufacturing_grid > 0 ? manufacturing_grid_dbu(tech, dbu)
                                     : std::nullopt;
}
double signal_track_pitch(const Technology &tech) {
  const auto base = routing_stack_base(tech);
  if (base >= tech.routing_layers.size()) {
    return 0;
  }
  const auto &layer = tech.layers.at(tech.routing_layers[base]);
  const double pitch = layer.direction == "VERTICAL" ? layer.pitch_x : layer.pitch_y;
  return std::isfinite(pitch) && pitch > 0 ? pitch : 0;
}

size_t routing_stack_base(const Technology &tech) {
  std::set<std::string_view> pin_metals;
  for (const auto &[name, macro] : tech.macros) {
    if (!macro.klass.starts_with("CORE") || macro.virtual_proxy) {
      continue;
    }
    for (const auto &[pin_name, pin] : macro.pins) {
      if (pin.use == "POWER" || pin.use == "GROUND") {
        continue;
      }
      for (const auto &shape : pin.shapes) {
        if (!shape.rect.empty()) {
          pin_metals.insert(shape.layer);
        }
      }
    }
  }
  const auto &order = tech.routing_layers;
  // Some CORE cells expose backside signal shapes as well as frontside pins.
  // Use the frontside shapes to find the base for the signal access stack.
  const auto frontside = [&](const auto &layer) {
    return !tech.layers.at(layer).rules.modeled_properties.contains(
        "LEF58_BACKSIDE");
  };
  auto lowest = std::ranges::find_if(order, [&](const auto &layer) {
    return frontside(layer) && pin_metals.contains(layer);
  });
  if (lowest == order.end()) {
    lowest = std::ranges::find_if(order, frontside);
  }
  // The track router needs two crossing metals above its base. When every cell
  // exposes only upper pins, the crossing pair can include the pin metal itself
  // and a track below it.
  if (lowest == order.end()) {
    return 0;
  }
  while (lowest != order.begin() && order.end() - lowest < 3 &&
         frontside(*std::prev(lowest))) {
    --lowest;
  }
  return size_t(lowest - order.begin());
}
Technology read_lef(const std::vector<std::string> &paths) {
  std::scoped_lock lock(reader_mutex);
  LefContext c;
  if (paths.empty()) {
    throw std::runtime_error("no LEF inputs");
  }
  for (const auto &path : paths) {
    // gzopen reads plain and gzip streams. Si2 passes this handle back to the
    // supplied read callback.
    std::unique_ptr<gzFile_s, decltype(&gzclose)> file(
        gzopen(path.c_str(), "rb"), gzclose);
    if (!file) {
      throw std::runtime_error("cannot open LEF: " + path);
    }
    c.file_macros.clear();
    // The parser keeps process-wide state. Release it on every exit, including
    // a callback that throws.
    struct Parser_cleanup {
      ~Parser_cleanup() {
        lefrUnsetReadFunction();
        lefrClear();
      }
    };
    lefrInit();
    reader_message.clear();
    lefrSetLogFunction(keep_reader_message);
    const Parser_cleanup cleanup;
    // An abstract or an extension-property LEF may describe a partial routing
    // layer.
    lefrSetRelaxMode();
    lefrSetReadFunction(
        [](FILE *handle, char *buffer, size_t length) -> size_t {
          const auto count =
              gzread(reinterpret_cast<gzFile>(handle), buffer,
                     static_cast<unsigned>(std::min<size_t>(length, INT_MAX)));
          return count < 0 ? 0 : static_cast<size_t>(count);
        });
    lefrSetUnitsCbk(units_cb);
    lefrSetVersionCbk([](lefrCallbackType_e, double v, lefiUserData d) {
      static_cast<LefContext *>(d)->tech.lef_version = v;
      return 0;
    });
    lefrSetBusBitCharsCbk(
        [](lefrCallbackType_e, const char *v, lefiUserData d) {
          static_cast<LefContext *>(d)->tech.bus_bits = v;
          return 0;
        });
    lefrSetDividerCharCbk(
        [](lefrCallbackType_e, const char *v, lefiUserData d) {
          static_cast<LefContext *>(d)->tech.divider = v;
          return 0;
        });
    lefrSetCaseSensitiveCbk([](lefrCallbackType_e, int v, lefiUserData d) {
      static_cast<LefContext *>(d)->tech.case_sensitive = v != 0;
      return 0;
    });
    lefrSetNoWireExtensionCbk(
        [](lefrCallbackType_e, const char *v, lefiUserData d) {
          static_cast<LefContext *>(d)->tech.no_wire_extension_at_pin =
              std::string_view(v) == "ON";
          return 0;
        });
    lefrSetPropCbk([](lefrCallbackType_e, lefiProp *p, lefiUserData d) {
      if (std::string_view(p->propType()) == "library" && p->hasString()) {
        static_cast<LefContext *>(d)
            ->tech.library_rules[p->propName()]
            .emplace_back(p->string());
      }
      return 0;
    });
    lefrSetNonDefaultCbk(lef_ndr_cb);
    lefrSetSpacingCbk(same_net_cb);
    lefrSetFixedMaskCbk(fixed_mask_cb);
    lefrSetUseMinSpacingCbk(min_spacing_cb);
    lefrSetClearanceMeasureCbk(clearance_cb);
    lefrSetManufacturingCbk(manufacturing_grid_cb);
    lefrSetMaxStackViaCbk(
        [](lefrCallbackType_e, lefiMaxStackVia *v, lefiUserData d) {
          auto &c2 = *static_cast<LefContext *>(d);
          Max_via_stack rule{v->maxStackVia(), {}, {}};
          if (v->hasMaxStackViaRange()) {
            rule.bottom = v->maxStackViaBottomLayer();
            rule.top = v->maxStackViaTopLayer();
          }
          if (rule.limit < 1 ||
              (c2.tech.max_via_stack && *c2.tech.max_via_stack != rule)) {
            c2.error = "invalid or conflicting MAXVIASTACK";
            return 1;
          }
          c2.tech.max_via_stack = std::move(rule);
          return 0;
        });
    lefrSetSiteCbk(site_cb);
    lefrSetLayerCbk(layer_cb);
    lefrSetViaCbk(lef_via_cb);
    lefrSetViaRuleCbk(via_rule_cb);
    lefrSetMacroBeginCbk(macro_begin_cb);
    lefrSetMacroCbk(macro_cb);
    lefrSetPinCbk(pin_cb);
    lefrSetObstructionCbk(obstruction_cb);
    const int rc =
        lefrRead(reinterpret_cast<FILE *>(file.get()), path.c_str(), &c);
    int stream_error = Z_OK;
    const char *message = gzerror(file.get(), &stream_error);
    if (stream_error != Z_OK && stream_error != Z_STREAM_END) {
      throw std::runtime_error("LEF read failed: " + path + ": " + message);
    }
    if (rc || !c.error.empty()) {
      throw std::runtime_error("LEF read failed: " + path + ": " +
                               (c.error.empty() ? reader_message : c.error));
    }
  }
  if (c.tech.dbu <= 0) {
    throw std::runtime_error("invalid LEF database units");
  }
  // A layer may have been supplied in a separate technology LEF. Check the
  // cap once after all input files and include every width/run-length row.
  const auto validate_mask = [&](const std::string &name, const Shape &shape) {
    const auto masks = c.tech.layer_masks.find(shape.layer);
    if (shape.obstruction_rule.mask < 0 ||
        (masks != c.tech.layer_masks.end() &&
         shape.obstruction_rule.mask > masks->second)) {
      throw std::runtime_error("invalid LEF mask: " + name + "/" + shape.layer);
    }
  };
  for (const auto &[name, via] : c.tech.vias) {
    for (const auto &shape : via.shapes) {
      validate_mask(name, shape);
    }
  }
  const auto &limits = c.spacing_limit;
  for (const auto &[name, macro] : c.tech.macros) {
    macro.for_each_shape([&](const Shape &shape) {
      validate_mask(name, shape);
      const auto limit = limits.find(shape.layer);
      if (shape.obstruction_rule.has_spacing() && limit != limits.end() &&
          shape.obstruction_rule.microns > limit->second + 1e-12) {
        throw std::runtime_error("LEF SPACING exceeds layer maximum: " + name +
                                 "/" + shape.layer);
      }
    });
  }
  // Antenna limits apply to connected nets. Keep their raw text separate
  // from local geometry rules after merging all layer extensions.
  std::map<std::string, std::string> antenna_layers;
  const auto retain_antenna = [&](const std::string& name, auto& rules) {
    for (auto it = rules.properties.begin(); it != rules.properties.end();) {
      const auto& key = it->first;
      if (!key.starts_with("LEF58_ANTENNA") && !key.starts_with("LEF57_ANTENNA")) {
        ++it;
        continue;
      }
      auto& layers = antenna_layers[key];
      if (!layers.empty()) {
        layers += ", ";
      }
      layers += name;
      rules.unsupported.erase("PROPERTY " + key);
      c.tech.other_layer_properties[name].insert(rules.properties.extract(it++));
    }
  };
  const auto backside = [](const auto &name, auto &rules) {
    const auto it = rules.properties.find("LEF58_BACKSIDE");
    if (it == rules.properties.end()) {
      return false;
    }
    for (const auto &text : it->second) {
      if (lef58_tokens(text) != std::vector<std::string>{"BACKSIDE", ";"}) {
        throw std::runtime_error("invalid LEF58_BACKSIDE on layer " + name);
      }
    }
    rules.unsupported.erase("PROPERTY LEF58_BACKSIDE");
    return true;
  };
  for (auto &[name, layer] : c.tech.layers) {
    auto &rules = layer.rules;
    retain_antenna(name, rules);
    if (backside(name, rules)) {
      rules.modeled_properties.insert(
          rules.properties.extract("LEF58_BACKSIDE"));
    }
  }
  for (auto &[name, layer] : c.tech.cut_layers) {
    retain_antenna(name, layer);
    const bool back = backside(name, layer);
    const auto types = layer.properties.find("LEF58_TYPE");
    if (types == layer.properties.end()) {
      continue;
    }
    for (const auto &text : types->second) {
      const auto words = lef58_tokens(text);
      if (words.size() < 2 || words[0] != "TYPE" || words[1] != "TSV") {
        continue;
      }
      if (back || types->second.size() != 1 || words.back() != ";") {
        throw std::runtime_error(
            "invalid or conflicting TSV type on cut layer " + name);
      }
      if (words.size() == 3) {
        continue; // unnamed endpoints
      }
      const auto &order = c.tech.routing_layers;
      if (words.size() != 6 || words[2] != "LAYER" ||
          !c.tech.layers.contains(words[4]) ||
          std::ranges::find(order, words[3]) >=
              std::ranges::find(order, words[4])) {
        throw std::runtime_error("invalid TSV routing layers on cut layer " +
                                 name);
      }
      layer.tsv_layers.emplace(words[3], words[4]);
    }
  }
  if (const auto &stack = c.tech.max_via_stack;
      stack && !stack->bottom.empty()) {
    const auto &metals = c.tech.routing_layers;
    auto lo = std::ranges::find(metals, stack->bottom),
         hi = std::ranges::find(metals, stack->top);
    if (hi == metals.end() || lo >= hi) {
      throw std::runtime_error("invalid MAXVIASTACK RANGE " + stack->bottom +
                               " " + stack->top);
    }
  }
  read_width_via_rules(c.tech);
  if (const auto it = c.tech.library_rules.find("LHD_POLICY"); it != c.tech.library_rules.end()) {
    if (it->second.size() != 1) {
      throw std::invalid_argument("multiple LEF LHD_POLICY definitions");
    }
    c.tech.policy = parse_tech_policy(it->second.front());
  }
  for (const auto& [key, layers] : antenna_layers) {
    diag::warn("inou.lefdef", "antenna-property-unchecked", "unsupported")
        .msg("Retained {} on {} without checking it. LiveHD does not perform antenna analysis or repair", key, layers)
        .emit();
  }
  std::map<std::string, std::string> unchecked;
  for (const auto& name : c.tech.routing_layers) {
    // The unit only scales distances, which play no part here.
    auto            layer = c.tech.layers.at(name);
    Metal_extension rules;
    rules.read(layer, 1000);
    for (const auto& rule : rules.unchecked) {
      unchecked[rule] += " " + name;
    }
  }
  for (const auto& [name, cut] : c.tech.cut_layers) {
    for (const auto& rule : unchecked_cut_rules(cut, c.tech.dbu, c.tech.routing_layers)) {
      unchecked[rule] += " " + name;
    }
  }
  std::string rules_without_check;
  for (const auto& [rule, layers] : unchecked) {
    rules_without_check += (rules_without_check.empty() ? "" : "; ") + rule + " on" + layers;
  }
  if (!rules_without_check.empty()) {
    diag::warn("inou.lefdef", "layer-rule-unchecked", "unsupported")
        .msg("Layer rules read but not checked, left to sign-off DRC: {}", rules_without_check)
        .emit();
  }
  return std::move(c.tech);
}
namespace {
void resolve_library_rules(Floorplan &fp, const Technology &tech) {
  const auto resolve = [&](const std::string &name) {
    if (name.empty() || fp.nondefault_rules.contains(name)) {
      return;
    }
    const auto it = tech.nondefault_rules.find(name);
    if (it == tech.nondefault_rules.end()) {
      return; // validate_wires diagnoses the unresolved reference with the net
              // name.
    }
    fp.snapshot_ndr.library_rules.insert(name);
    auto &widths = fp.nondefault_rules[name];
    Snapshot_ndr::Spacing spacing{it->second.hard, {}};
    const auto units = [&](double value) {
      const auto dbu = rounded_dbu(value * fp.dbu, 1e-6);
      if (!dbu || *dbu < 0) {
        throw std::runtime_error("unrepresentable LEF nondefault rule: " +
                                 name);
      }
      return *dbu;
    };
    for (const auto &[layer, entry] : it->second.layers) {
      // DEF path ends extend by half the wire width. Another extension would
      // change the reconstructed metal.
      if (entry.wire_extension &&
          (!entry.width ||
           std::abs(*entry.wire_extension - *entry.width / 2) * fp.dbu >
               1e-6)) {
        throw std::runtime_error(
            "unsupported LEF nondefault rule wire extension: " + name + "/" +
            layer);
      }
      if (entry.width) {
        widths[layer] = units(*entry.width);
      }
      if (entry.spacing) {
        spacing.layers[layer] = units(*entry.spacing);
      }
    }
    if (spacing.hard || !spacing.layers.empty()) {
      fp.snapshot_ndr.spacing.emplace(name, std::move(spacing));
    }
  };
  for (const auto &[net, name] : fp.snapshot_ndr.net_rules) {
    resolve(name);
  }
  for (const auto &net : fp.nets) {
    for (const auto &wire : net.wires) {
      for (const auto &path : wire.paths) {
        resolve(path.taper_rule);
      }
    }
  }
}
// The Si2 reader takes a FILE*: text in memory is read through one, as the file
// it was written to would be.
File open_text(const std::string &text, const std::string &name) {
  File file(text.empty()
                ? std::fopen("/dev/null", "r")
                : fmemopen(const_cast<char *>(text.data()), text.size(), "r"));
  if (!file) {
    throw std::runtime_error("cannot open physical input: " + name);
  }
  return file;
}
// The lines of the special nets in a DEF file, and the identity of all of its
// text that decides how they read: equal identities mean equal special nets.
struct Special_section {
  off_t begin = 0, end = 0;
  uint64_t id = hash_util::kFnv1a64_offset;
};
// A line with one component, or with the head of their section, and no string,
// which could reach beyond the line. These lines are most of what changes from
// one placement to the next, and they say nothing about the special nets.
bool component_line(const char *line, size_t size) {
  return (std::strncmp(line, "- ", 2) == 0 || std::strncmp(line, "COMPONENTS ", 11) == 0) && std::strcspn(line, ";\"") + 2 == size
         && std::strcmp(line + size - 2, ";\n") == 0;
}
// To hash a power grid takes a small part of the time that the parser needs
// for it. The file is at its start before and after.
std::optional<Special_section> find_special_section(FILE *file) {
  if (std::fseek(file, 0, SEEK_SET) != 0) {
    return std::nullopt;  // a pipe gives its text once
  }
  struct Line {
    char *text = nullptr;
    size_t room = 0;
    ~Line() { std::free(text); }
  } line;
  Special_section section;
  off_t at = 0;
  bool inside = false, complete = false;
  for (ssize_t n; !complete && (n = getline(&line.text, &line.room, file)) > 0; at += n) {
    if (!inside && std::strchr(line.text, '&')) {
      break;  // an alias can stand for any text
    }
    if (!inside && component_line(line.text, size_t(n))) {
      continue;
    }
    section.id = hash_util::fnv1a64(std::string_view(line.text, size_t(n)), section.id);
    if (!inside && std::strncmp(line.text, "SPECIALNETS ", 12) == 0) {
      inside = true;
      section.begin = at;
    } else if (inside && std::strcmp(line.text, "END SPECIALNETS\n") == 0) {
      complete = true;
      section.end = at + n;
    }
  }
  std::rewind(file);
  return complete ? std::optional(section) : std::nullopt;
}
// What the parser reads of a file with a section that it must not see. Its read
// function carries no caller data.
struct Reader_gap {
  off_t at = 0, begin = 0, end = 0;
} reader_gap;  // guarded by reader_mutex
size_t read_around_gap(FILE *file, char *buffer, size_t size) {
  auto &gap = reader_gap;
  if (gap.at == gap.begin) {
    if (fseeko(file, gap.end, SEEK_SET) != 0) {
      return 0;
    }
    gap.at = gap.end;
  }
  if (gap.at < gap.begin) {
    size = std::min(size, size_t(gap.begin - gap.at));
  }
  const size_t n = std::fread(buffer, 1, size, file);
  gap.at += off_t(n);
  return n;
}
// One pass of the parser over the file, without the lines of `known_section`.
int parse_def(FILE *file, const std::string &path, DefContext &c, const Special_section *known_section) {
  struct Setup {
    Setup() { defrInit(); }
    ~Setup() { defrClear(); }  // also after an exception from a callback
  } const setup;
  reader_message.clear();
  defrSetLogFunction(known_section ? note_reader_message : keep_reader_message);
  if (known_section) {
    reader_gap = {0, known_section->begin, known_section->end};
    defrSetReadFunction(read_around_gap);
  }
  defrSetUnitsCbk(def_units_cb);
  defrSetDesignCbk(def_design_cb);
  defrSetDieAreaCbk(die_cb);
  defrSetRowCbk(row_cb);
  register_tracks<DefContext>();
  defrSetGcellGridCbk(gcell_grid_cb);
  defrSetComponentCbk(component_cb);
  defrSetPinCbk(terminal_cb);
  defrSetNetCbk(net_cb);
  defrSetSNetCbk(net_cb);
  defrSetSNetWireCbk(special_wire_cb);
  defrSetSNetPartialPathCbk(special_wire_cb);
  defrSetViaCbk(via_cb);
  defrSetNonDefaultCbk(nondefault_cb);
  defrSetAddPathToNet();
  defrSetBlockageCbk(blockage_cb);
  return defrRead(file, path.c_str(), &c, 1);
}
Floorplan read_def_impl(const std::string &path, bool snapshot, const Technology *tech, const std::string *text = nullptr, const Floorplan *known = nullptr) {
  std::scoped_lock lock(reader_mutex);
  auto file = text ? open_text(*text, path) : open_file(path);
  const auto section = find_special_section(file.get());
  DefContext c;
  const auto start = [&] {
    c = {};
    c.snapshot = snapshot;
    c.known = known;
  };
  start();
  int rc = 0;
  if (section && known && known->special_nets_text && known->special_nets_text->id == section->id) {
    rc = parse_def(file.get(), path, c, &*section);
    if (rc || !c.error.empty() || !reader_message.empty() || !c.fp.special_nets.empty()) {
      // Read all of it: a message names the line in the whole file.
      std::rewind(file.get());
      start();
    } else {
      c.fp.special_nets = known->special_nets_text->nets;
      c.fp.special_nets_text = known->special_nets_text;
    }
  }
  if (!c.fp.special_nets_text) {
    rc = parse_def(file.get(), path, c, nullptr);
    if (section) {
      c.fp.special_nets_text = std::make_shared<const Special_nets_text>(Special_nets_text{section->id, c.fp.special_nets});
    }
  }
  if (rc || !c.error.empty()) {
    throw std::runtime_error("DEF read failed: " + path + ": " +
                             (c.error.empty() ? reader_message : c.error));
  }
  c.fp.tracks = c.tracks.finish();
  if (tech) {
    resolve_library_rules(c.fp, *tech);
  }
  if (!snapshot) {
    validate_blockages(c.fp);
  }
  validate_wires(c.fp, c.fp.nets, false);
  validate_wires(c.fp, c.fp.special_nets, true);
  return std::move(c.fp);
}
} // namespace
Floorplan read_def(const std::string &path, const Floorplan *known) { return read_def_impl(path, false, nullptr, nullptr, known); }
Floorplan read_def_snapshot(const std::string &path, const Technology *tech) {
  return read_def_impl(path, true, tech);
}
Floorplan read_def_text(const std::string &text, const std::string &name) {
  return read_def_impl(name, false, nullptr, &text);
}
Floorplan read_def_snapshot_text(const std::string &text, const std::string &name, const Technology *tech, const Floorplan *known) {
  return read_def_impl(name, true, tech, &text, known);
}
bool snapshot_as_full_read(Floorplan &fp) {
  // The two readers differ only in the callbacks of BLOCKAGES, nondefault rules
  // (spacing, net assignment, TAPER) and in the LEF library rules a snapshot
  // resolves; read_def then checks the blockages. A snapshot without any of
  // these went through the same callbacks with the same results.
  if (!fp.snapshot_blockages.empty() || fp.snapshot_ndr != Snapshot_ndr{}) {
    return false;
  }
  validate_blockages(fp);
  return true;
}
int64_t frame_step_dbu(const std::string &def,
                       const std::vector<std::string> &lefs, Frame_step step) {
  struct Grid {
    Frame_step step;
    Def_tracks tracks{};
    std::string error{};
    int64_t dbu = Floorplan{}.dbu, spacing = 0;
    std::set<std::pair<std::string, bool>>
        sites{}; // site and whether the row swaps its axes
    std::set<std::string> masters{};
    bool done = false;
  } grid{step};
  {
    std::scoped_lock lock(reader_mutex);
    auto file = open_file(def);
    defrInit();
    defrSetUnitsCbk([](defrCallbackType_e, double units, defiUserData data) {
      static_cast<Grid *>(data)->dbu = std::llround(units);
      return 0;
    });
    if (step == Frame_step::site_width) {
      defrSetRowCbk([](defrCallbackType_e, defiRow *row, defiUserData data) {
        auto &g = *static_cast<Grid *>(data);
        if (!g.spacing && row->hasDoStep() && row->xStep() > 0) {
          g.spacing = std::llround(row->xStep());
        }
        if (!g.spacing) {
          g.sites.emplace(row->macro(),
                          swaps_axes(parse_orientation(row->orientStr())));
        }
        return 0;
      });
      defrSetComponentCbk(
          [](defrCallbackType_e, defiComponent *component, defiUserData data) {
            static_cast<Grid *>(data)->masters.insert(component->name());
            return 0;
          });
    } else {
      register_tracks<Grid>();
    }
    // Only a rowless site query needs the component masters. No query needs the
    // signal netlist.
    const auto stop = [](defrCallbackType_e section, int, defiUserData data) {
      auto &g = *static_cast<Grid *>(data);
      if (section == defrComponentStartCbkType &&
          g.step == Frame_step::site_width && !g.spacing && g.sites.empty()) {
        return 0;
      }
      g.done = true;
      return STOP_PARSE;
    };
    defrSetComponentStartCbk(stop);
    defrSetStartPinsCbk(stop);
    defrSetSNetStartCbk(stop);
    defrSetNetStartCbk(stop);
    const int rc = defrRead(file.get(), def.c_str(), &grid, 1);
    defrClear();
    if (!grid.error.empty()) {
      throw std::runtime_error(grid.error + " in " + def);
    }
    if (rc && !grid.done) {
      throw std::runtime_error("cannot read DEF grid from " + def);
    }
  }
  for (const auto &track : grid.tracks.finish()) {
    if (track.step > 0 && (!grid.spacing || track.step < grid.spacing)) {
      grid.spacing = track.step;
    }
  }
  if (grid.spacing > 0) {
    return grid.spacing;
  }
  const auto tech = read_lef(lefs);
  const auto dbu = [&](double um) {
    return rounded_dbu(um * grid.dbu, INFINITY).value_or(0);
  };
  if (step == Frame_step::track_pitch) {
    for (const auto &name : tech.routing_layers) {
      const auto &layer = tech.layers.at(name);
      const auto pitch = dbu(layer.direction == "HORIZONTAL" ? layer.pitch_y
                             : layer.direction == "VERTICAL" ? layer.pitch_x
                                                             : 0);
      if (pitch > 0 && (!grid.spacing || pitch < grid.spacing)) {
        grid.spacing = pitch;
      }
    }
    if (!grid.spacing) {
      throw std::runtime_error(
          "missing routing-track pitch: provide DEF TRACKS STEP or LEF "
          "routing-layer DIRECTION and PITCH");
    }
    return grid.spacing;
  }
  if (grid.sites.empty()) {
    for (const auto &name : grid.masters) {
      const auto m = tech.macros.find(name);
      if (m != tech.macros.end() && m->second.klass.starts_with("CORE") &&
          !m->second.site.empty()) {
        grid.sites.emplace(m->second.site, false);
      }
    }
    if (grid.sites.empty()) {
      for (const auto &[name, site] : tech.sites) {
        if (site.klass == "CORE") {
          grid.sites.emplace(name, false);
        }
      }
    }
  }
  for (const auto &[name, rotated] : grid.sites) {
    const auto it = tech.sites.find(name);
    const auto width = it == tech.sites.end() ? 0
                                              : dbu(rotated ? it->second.height
                                                            : it->second.width);
    if (width <= 0) {
      throw std::runtime_error(
          "missing row site width for " + name +
          ": provide DEF ROW STEP or matching LEF SITE SIZE");
    }
    if (grid.spacing && grid.spacing != width) {
      throw std::runtime_error(
          "ambiguous row site width: compatible LEF sites have different "
          "widths; specify the placement site in DEF ROW");
    }
    grid.spacing = width;
  }
  if (!grid.spacing) {
    throw std::runtime_error("missing row site width: provide DEF ROW STEP or "
                             "a compatible LEF CORE SITE SIZE");
  }
  return grid.spacing;
}
void write_def(const Floorplan &fp, std::ostream &out) {
  if (!fp.snapshot_blockages.empty()) {
    throw std::runtime_error(
        "placement DEF writer cannot discard snapshot blockages");
  }
  validate_blockages(fp);
  validate_wires(fp, fp.nets, false);
  validate_wires(fp, fp.special_nets, true);
  for (const auto &grid : fp.gcell_grid) {
    if ((grid.axis != "X" && grid.axis != "Y") || grid.count <= 0 ||
        grid.step <= 0) {
      throw std::runtime_error("invalid DEF GCELLGRID");
    }
  }
  for (const auto &via : fp.vias) {
    if (via.generated ? !via.shapes.empty() : via.shapes.empty()) {
      throw std::runtime_error(
          "DEF via must have either generated or explicit geometry: " +
          via.name);
    }
  }
  for (const auto &[name, widths] : fp.nondefault_rules) {
    if (name.empty() || widths.empty()) {
      throw std::runtime_error("invalid DEF nondefault rule");
    }
    for (const auto &[layer, width] : widths) {
      if (layer.empty() || width <= 0 || width > INT32_MAX) {
        throw std::runtime_error("invalid DEF nondefault width");
      }
    }
  }
  const auto corners = [](const Rect &r) {
    return std::format("( {} {} ) ( {} {} )", std::llround(r.xl),
                       std::llround(r.yl), std::llround(r.xh),
                       std::llround(r.yh));
  };
  // "/" like every ORFS/Yosys netlist: OpenROAD splits `inst/pin` (findITerm,
  // the SDC and platform scripts) on the divider, and LiveHD's flattened
  // instance names keep their own `.` path inside one name, as Yosys's do.
  out << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN "
      << identifier(fp.design) << " ;\nUNITS DISTANCE MICRONS " << fp.dbu
      << " ;\n";
  if (std::ranges::any_of(fp.nets, [](const Net &n) { return n.tie >= 0; })) {
    out << "PROPERTYDEFINITIONS\n  NET LHD_TIE INTEGER ;\nEND "
           "PROPERTYDEFINITIONS\n"; // synth.place.ignore_tie constants
  }
  out << "DIEAREA " << corners(fp.die) << " ;\n";
  for (const auto &row : fp.rows) {
    out << "ROW " << identifier(row.name) << ' ' << identifier(row.site) << ' '
        << row.x << ' ' << row.y << ' ' << orientation_name(row.orientation)
        << " DO " << row.count << " BY 1 STEP " << row.step << " 0 ;\n";
  }
  for (const auto &track : fp.tracks) {
    out << "TRACKS " << track.axis << ' ' << track.start << " DO "
        << track.count << " STEP " << track.step;
    if (track.mask) {
      out << " MASK " << track.mask << (track.same_mask ? " SAMEMASK" : "");
    }
    out << " LAYER " << identifier(track.layer) << " ;\n";
  }
  for (const auto &grid : fp.gcell_grid) {
    out << "GCELLGRID " << grid.axis << ' ' << grid.start << " DO "
        << grid.count << " STEP " << grid.step << " ;\n";
  }
  if (!fp.vias.empty()) {
    out << "VIAS " << fp.vias.size() << " ;\n";
    for (const auto &via : fp.vias) {
      out << "- " << identifier(via.name);
      if (via.generated) {
        const auto &g = *via.generated;
        out << " + VIARULE " << identifier(g.rule) << " + CUTSIZE "
            << g.cut_size[0] << ' ' << g.cut_size[1] << " + LAYERS "
            << identifier(g.layers[0]) << ' ' << identifier(g.layers[1]) << ' '
            << identifier(g.layers[2]) << " + CUTSPACING " << g.cut_spacing[0]
            << ' ' << g.cut_spacing[1] << " + ENCLOSURE " << g.enclosure[0]
            << ' ' << g.enclosure[1] << ' ' << g.enclosure[2] << ' '
            << g.enclosure[3];
        if (g.row_col) {
          out << " + ROWCOL " << (*g.row_col)[0] << ' ' << (*g.row_col)[1];
        }
        if (g.origin) {
          out << " + ORIGIN " << (*g.origin)[0] << ' ' << (*g.origin)[1];
        }
        if (g.offset) {
          out << " + OFFSET " << (*g.offset)[0] << ' ' << (*g.offset)[1] << ' '
              << (*g.offset)[2] << ' ' << (*g.offset)[3];
        }
      }
      for (const auto &shape : via.shapes) {
        out << " + RECT " << identifier(shape.layer) << ' '
            << corners(shape.rect);
      }
      out << " ;\n";
    }
    out << "END VIAS\n";
  }
  const auto local_ndrs =
      std::ranges::count_if(fp.nondefault_rules, [&](const auto &rule) {
        return !fp.snapshot_ndr.library_rules.contains(rule.first);
      });
  if (local_ndrs) {
    out << "NONDEFAULTRULES " << local_ndrs << " ;\n";
    for (const auto &[name, widths] : fp.nondefault_rules) {
      if (fp.snapshot_ndr.library_rules.contains(name)) {
        continue;
      }
      out << "- " << identifier(name);
      for (const auto &[layer, width] : widths) {
        out << " + LAYER " << identifier(layer) << " WIDTH " << width;
      }
      out << " ;\n";
    }
    out << "END NONDEFAULTRULES\n";
  }
  out << "COMPONENTS " << fp.components.size() << " ;\n";
  for (const auto &c : fp.components) {
    out << "- " << identifier(c.name) << ' ' << identifier(c.macro);
    if (c.place.status == Status::UNPLACED) {
      out << " + UNPLACED";
    } else {
      out << " + " << status_name(c.place.status) << " ( " << c.place.x << ' '
          << c.place.y << " ) " << orientation_name(c.place.orientation);
    }
    out << " ;\n";
  }
  out << "END COMPONENTS\nPINS " << fp.terminals.size() << " ;\n";
  for (const auto &p : fp.terminals) {
    out << "- " << identifier(p.name) << " + NET " << identifier(p.net)
        << " + DIRECTION " << p.direction << " + USE " << p.use;
    for (const auto &shape : p.shapes) {
      out << " + LAYER " << identifier(shape.layer) << ' '
          << corners(shape.rect);
    }
    out << " + " << status_name(p.status) << " ( " << p.x << ' ' << p.y << " ) "
        << orientation_name(p.orientation) << " ;\n";
  }
  out << "END PINS\n";
  const auto write_nets = [&](const std::vector<Net> &nets,
                              const char *section) {
    out << section << ' ' << nets.size() << " ;\n";
    for (const auto &net : nets) {
      out << "- " << identifier(net.name);
      for (const auto &c : net.connections) {
        out << " ( " << identifier(c.instance) << ' ' << identifier(c.pin)
            << " )";
      }
      if (!net.use.empty()) {
        out << " + USE " << net.use;
      }
      if (net.tie >= 0) {
        out << " + PROPERTY LHD_TIE " << net.tie;
      }
      for (const auto &wire : net.wires) {
        for (size_t i = 0; i < wire.paths.size(); ++i) {
          const auto &route = wire.paths[i];
          out << (i ? " NEW " : " + " + wire.type + " ")
              << identifier(route.layer);
          if (!route.taper_rule.empty()) {
            out << " TAPERRULE " << identifier(route.taper_rule);
          }
          if (route.width) {
            out << ' ' << *route.width;
          }
          if (!route.shape.empty()) {
            out << " + SHAPE " << route.shape;
          }
          for (const auto &step : route.steps) {
            if (const auto *point = std::get_if<Route_point>(&step)) {
              out << " ( " << point->x << ' ' << point->y;
              if (point->extension) {
                out << ' ' << *point->extension;
              }
              out << " )";
            } else if (const auto *rect = std::get_if<Route_rect>(&step)) {
              out << " RECT ( " << rect->xl << ' ' << rect->yl << ' '
                  << rect->xh << ' ' << rect->yh << " )";
            } else {
              const auto &via = std::get<Route_via>(step);
              out << ' ' << identifier(via.name);
              if (via.orientation != Orientation::N) {
                out << ' ' << orientation_name(via.orientation);
              }
            }
          }
        }
      }
      out << " ;\n";
    }
    out << "END " << section << '\n';
  };
  if (!fp.special_nets.empty()) {
    write_nets(fp.special_nets, "SPECIALNETS");
  }
  write_nets(fp.nets, "NETS");
  if (!fp.blockages.empty()) {
    out << "BLOCKAGES " << fp.blockages.size() << " ;\n";
    for (const auto &blockage : fp.blockages) {
      out << "- PLACEMENT";
      if (blockage.soft) {
        out << " + SOFT";
      }
      if (!blockage.component.empty()) {
        out << " + COMPONENT " << identifier(blockage.component);
      }
      for (const auto &r : blockage.rectangles) {
        out << " RECT " << corners(r);
      }
      out << " ;\n";
    }
    out << "END BLOCKAGES\n";
  }
  out << "END DESIGN\n";
}
void write_def(const Floorplan &fp, const std::string &path) {
  // Serialize first: a frame the writer rejects must not open (and truncate)
  // the output.
  std::ostringstream text;
  write_def(fp, text);
  std::ofstream out(path);
  if (!out) {
    throw std::runtime_error("cannot write DEF: " + path);
  }
  out << text.view();
  out.close();
  if (!out) {
    throw std::runtime_error("failed writing DEF: " + path);
  }
}
void verify_def_roundtrip(const Floorplan &a, const Floorplan &b) {
  if (a.nondefault_rules != b.nondefault_rules ||
      a.snapshot_ndr != b.snapshot_ndr) {
    throw std::runtime_error("DEF roundtrip changed nondefault rules");
  }
  if (a.gcell_grid != b.gcell_grid) {
    throw std::runtime_error("DEF roundtrip changed gcell grid");
  }
  if (a.vias != b.vias || a.special_nets != b.special_nets) {
    throw std::runtime_error("DEF roundtrip changed vias or special nets");
  }
  if (a.design != b.design || a.dbu != b.dbu || a.die != b.die ||
      a.rows != b.rows || a.tracks != b.tracks || a.terminals != b.terminals ||
      a.nets != b.nets || a.blockages != b.blockages ||
      a.snapshot_blockages != b.snapshot_blockages ||
      a.components.size() != b.components.size()) {
    const auto field = a.design != b.design         ? "design"
                       : a.dbu != b.dbu             ? "units"
                       : a.die != b.die             ? "die"
                       : a.rows != b.rows           ? "rows"
                       : a.tracks != b.tracks       ? "tracks"
                       : a.terminals != b.terminals ? "terminals"
                       : a.nets != b.nets           ? "nets"
                       : a.blockages != b.blockages ? "blockages"
                       : a.snapshot_blockages != b.snapshot_blockages
                           ? "snapshot blockages"
                           : "component count";
    std::string detail;
    if (a.nets != b.nets) {
      detail = " (nets " + std::to_string(a.nets.size()) + " -> " +
               std::to_string(b.nets.size()) + ")";
      for (size_t i = 0; i < std::min(a.nets.size(), b.nets.size()); ++i) {
        if (a.nets[i] != b.nets[i]) {
          detail += " at " + std::to_string(i) + ": " + a.nets[i].name +
                    " -> " + b.nets[i].name + " connections " +
                    std::to_string(a.nets[i].connections.size()) + " -> " +
                    std::to_string(b.nets[i].connections.size());
          for (size_t j = 0; j < std::min(a.nets[i].connections.size(),
                                          b.nets[i].connections.size());
               ++j) {
            if (a.nets[i].connections[j] != b.nets[i].connections[j]) {
              detail += " endpoint " + a.nets[i].connections[j].instance + ":" +
                        a.nets[i].connections[j].pin + " -> " +
                        b.nets[i].connections[j].instance + ":" +
                        b.nets[i].connections[j].pin;
              break;
            }
          }
          break;
        }
      }
    }
    throw std::runtime_error(
        std::string("DEF roundtrip changed floorplan/connectivity: ") + field +
        detail);
  }
  for (size_t i = 0; i < a.components.size(); ++i) {
    auto c = a.components[i];
    c.place.width = c.place.height = 0;
    if (c.place.status == Status::LOCKED) {
      c.place.status = Status::FIXED;
    }
    if (c != b.components[i]) {
      throw std::runtime_error("DEF roundtrip changed component: " + c.name);
    }
  }
}
namespace {
// Sweep large physical-only obstacle inventories without subtracting every
// previously accepted rectangle. Fixed bodies own overlap, then hard masks,
// then soft masks. The small-input path below retains its historical partition.
std::vector<Placement_exclusion>
sweep_exclusions(const Floorplan &fp, const Rect &domain,
                 const std::vector<Rect> &occupied) {
  struct Event {
    double y, xl, xh;
    size_t kind;
    int delta;
  };
  std::vector<Event> events;
  std::vector<double> xs;
  const auto add = [&](const Rect &r, size_t kind) {
    const auto c = r.intersection(domain);
    if (!c.empty()) {
      events.push_back({c.yl, c.xl, c.xh, kind, 1});
      events.push_back({c.yh, c.xl, c.xh, kind, -1});
      xs.push_back(c.xl);
      xs.push_back(c.xh);
    }
  };
  for (const auto &b : fp.blockages) {
    for (const auto &r : b.rectangles) {
      add(r, b.soft ? 1 : 0);
    }
  }
  for (const auto &r : occupied) {
    add(r, 2);
  }
  if (events.empty()) {
    return {};
  }
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
  std::sort(events.begin(), events.end(),
            [](const auto &a, const auto &b) { return a.y < b.y; });
  struct Node {
    std::array<int, 3> cover{};
    unsigned any = 0;
  };
  std::vector<Node> tree(4 * xs.size());
  const auto update = [&](auto &&self, size_t n, size_t l, size_t h, size_t ql,
                          size_t qh, size_t kind, int delta) -> void {
    if (qh <= l || h <= ql) {
      return;
    }
    auto &t = tree[n];
    if (ql <= l && h <= qh) {
      t.cover[kind] += delta;
    } else {
      const auto mid = (l + h) / 2;
      self(self, 2 * n, l, mid, ql, qh, kind, delta);
      self(self, 2 * n + 1, mid, h, ql, qh, kind, delta);
    }
    t.any = h - l > 1 ? tree[2 * n].any | tree[2 * n + 1].any : 0;
    for (size_t k = 0; k < 3; ++k) {
      if (t.cover[k] > 0) {
        t.any |= 1U << k;
      }
    }
  };
  struct Span {
    double xl, xh;
    Placement_mask kind;
  };
  std::vector<Span> spans;
  const auto emit = [&](size_t l, size_t h, Placement_mask kind) {
    if (!spans.empty() && spans.back().xh == xs[l] &&
        spans.back().kind == kind) {
      spans.back().xh = xs[h];
    } else {
      spans.push_back({xs[l], xs[h], kind});
    }
  };
  const auto collect = [&](auto &&self, size_t n, size_t l, size_t h,
                           std::array<int, 3> cover) -> void {
    const auto &t = tree[n];
    for (size_t k = 0; k < 3; ++k) {
      cover[k] += t.cover[k];
    }
    if (cover[2] || (!(cover[0] || cover[1]) && !(t.any & 3))) {
      return;
    }
    if (cover[0] && !(t.any & 4)) {
      emit(l, h, Placement_mask::hard);
      return;
    }
    if (cover[1] && !(t.any & 5)) {
      emit(l, h, Placement_mask::soft);
      return;
    }
    if (h - l > 1) {
      const auto mid = (l + h) / 2;
      self(self, 2 * n, l, mid, cover);
      self(self, 2 * n + 1, mid, h, cover);
    }
  };
  using Key = std::tuple<double, double, Placement_mask>;
  std::map<Key, size_t> previous;
  std::vector<Placement_exclusion> result;
  for (size_t i = 0; i < events.size();) {
    const double y = events[i].y;
    do {
      const auto &e = events[i++];
      const auto l = std::lower_bound(xs.begin(), xs.end(), e.xl) - xs.begin();
      const auto h = std::lower_bound(xs.begin(), xs.end(), e.xh) - xs.begin();
      update(update, 1, 0, xs.size() - 1, l, h, e.kind, e.delta);
    } while (i < events.size() && events[i].y == y);
    if (i == events.size()) {
      break;
    }
    spans.clear();
    collect(collect, 1, 0, xs.size() - 1, {});
    std::map<Key, size_t> next;
    for (const auto &s : spans) {
      const Key key{s.xl, s.xh, s.kind};
      const auto it = previous.find(key);
      if (it != previous.end() && result[it->second].rect.yh == y) {
        result[it->second].rect.yh = events[i].y;
        next.emplace(key, it->second);
      } else {
        next.emplace(key, result.size());
        result.push_back({{s.xl, y, s.xh, events[i].y}, s.kind});
      }
    }
    previous = std::move(next);
  }
  std::stable_partition(result.begin(), result.end(), [](const auto &e) {
    return e.kind == Placement_mask::hard;
  });
  return result;
}
} // namespace
std::vector<Placement_exclusion>
placement_exclusions(const Floorplan &fp, const Rect &domain,
                     const std::vector<Rect> &fixed_occupancy) {
  validate_blockages(fp);
  if (!std::isfinite(domain.xl) || !std::isfinite(domain.yl) ||
      !std::isfinite(domain.xh) || !std::isfinite(domain.yh) ||
      domain.xh <= domain.xl || domain.yh <= domain.yl) {
    throw std::invalid_argument("invalid placement exclusion domain");
  }
  std::vector<Rect> occupied;
  for (const auto &r : fixed_occupancy) {
    if (!std::isfinite(r.xl) || !std::isfinite(r.yl) || !std::isfinite(r.xh) ||
        !std::isfinite(r.yh) || r.xh < r.xl || r.yh < r.yl) {
      throw std::invalid_argument("invalid fixed placement occupancy");
    }
    if (const auto c = r.intersection(domain); !c.empty()) {
      occupied.push_back(c);
    }
  }
  for (const auto &blockage : fp.blockages) {
    if (!blockage.component.empty()) {
      const auto component = std::find_if(
          fp.components.begin(), fp.components.end(),
          [&](const auto &c) { return c.name == blockage.component; });
      if (component->place.status != Status::FIXED &&
          component->place.status != Status::LOCKED) {
        throw std::invalid_argument(
            "placement blockage associated with movable component: " +
            blockage.component);
      }
    }
  }
  size_t rectangles = occupied.size();
  for (const auto &blockage : fp.blockages) {
    rectangles += blockage.rectangles.size();
  }
  if (rectangles > 1024) {
    return sweep_exclusions(fp, domain, occupied);
  }
  std::vector<Placement_exclusion> result;
  // Hard geometry owns overlap with soft geometry. Each accepted piece is
  // subtracted from subsequent rectangles, so density sees a union once.
  for (bool soft : {false, true}) {
    for (const auto &blockage : fp.blockages) {
      if (blockage.soft != soft) {
        continue;
      }
      for (const auto &original : blockage.rectangles) {
        const auto clipped = original.intersection(domain);
        std::vector<Rect> pieces;
        if (!clipped.empty()) {
          pieces.push_back(clipped);
        }
        for (const auto &obstacle : occupied) {
          std::vector<Rect> next;
          for (const auto &r : pieces) {
            const auto overlap = r.intersection(obstacle);
            if (overlap.empty()) {
              next.push_back(r);
              continue;
            }
            for (const Rect piece :
                 {Rect{r.xl, r.yl, overlap.xl, r.yh},
                  Rect{overlap.xh, r.yl, r.xh, r.yh},
                  Rect{overlap.xl, r.yl, overlap.xh, overlap.yl},
                  Rect{overlap.xl, overlap.yh, overlap.xh, r.yh}}) {
              if (!piece.empty()) {
                next.push_back(piece);
              }
            }
          }
          pieces = std::move(next);
          if (pieces.empty()) {
            break;
          }
        }
        for (const auto &r : pieces) {
          result.push_back(
              {r, soft ? Placement_mask::soft : Placement_mask::hard});
          occupied.push_back(r);
        }
      }
    }
  }
  return result;
}
Floorplan rectangular_placement_frame(const Floorplan &original,
                                      const Technology &technology,
                                      std::vector<Rect> *routing_gaps) {
  validate_blockages(original);
  if (original.rows.empty() || original.dbu != technology.dbu) {
    throw std::invalid_argument(
        "placement frame needs original rows and matching LEF/DEF units");
  }
  const auto &first = original.rows.front();
  const auto site = technology.sites.find(first.site);
  if (site == technology.sites.end()) {
    throw std::invalid_argument("placement frame SITE missing from LEF: " +
                                first.site);
  }
  const auto width = site->second.width * technology.dbu,
             height = site->second.height * technology.dbu;
  if (!std::isfinite(width) || !std::isfinite(height) || width <= 0 ||
      height <= 0 || width > INT_MAX || height > INT_MAX) {
    throw std::invalid_argument(
        "placement frame needs finite positive site dimensions in DEF range");
  }
  const int64_t sw = std::llround(width);
  const int64_t rh = std::llround(height);
  if (sw <= 0 || rh <= 0) {
    throw std::invalid_argument(
        "placement frame needs positive site dimensions");
  }
  int64_t xl = first.x, yl = first.y, xh = first.x, yh = first.y;
  std::map<int64_t, std::vector<const Row *>> levels;
  for (const auto &row : original.rows) {
    const auto s = technology.sites.find(row.site);
    if (s == technology.sites.end() ||
        std::llround(s->second.width * technology.dbu) != sw ||
        std::llround(s->second.height * technology.dbu) != rh ||
        row.step != sw || row.count <= 0 || row.count > INT_MAX / sw ||
        (row.orientation != Orientation::N &&
         row.orientation != Orientation::FS) ||
        row.x < original.die.xl || row.y < original.die.yl ||
        row.x + row.count * sw > original.die.xh ||
        row.y + rh > original.die.yh) {
      throw std::invalid_argument("placement frame requires positive on-grid "
                                  "N/FS row segments within DIEAREA");
    }
    xl = std::min(xl, row.x);
    yl = std::min(yl, row.y);
    xh = std::max(xh, row.x + row.count * sw);
    yh = std::max(yh, row.y + rh);
    levels[row.y].push_back(&row);
  }
  if ((xh - xl) % sw || (yh - yl) % rh || (yh - yl) / rh > 1000000) {
    throw std::invalid_argument("placement frame row bounds are off-grid or "
                                "exceed the supported row count");
  }
  for (const auto &row : original.rows) {
    if ((row.x - xl) % sw || (row.y - yl) % rh) {
      throw std::invalid_argument(
          "placement frame row segments are off the common site lattice");
    }
  }
  Floorplan result = original;
  result.rows.clear();
  Placement_blockage missing;
  std::map<std::pair<int64_t, int64_t>, size_t> previous;
  for (int64_t y = yl; y < yh; y += rh) {
    auto &segments = levels[y];
    std::sort(segments.begin(), segments.end(),
              [](const auto *a, const auto *b) { return a->x < b->x; });
    const auto orientation =
        segments.empty() ? Orientation::N : segments.front()->orientation;
    int64_t cursor = xl;
    std::vector<std::pair<int64_t, int64_t>> gaps;
    for (const auto *row : segments) {
      if (row->site != segments.front()->site) {
        throw std::invalid_argument(
            "placement frame cannot combine different sites within a row band");
      }
      if (row->orientation != orientation || row->x < cursor) {
        throw std::invalid_argument("placement frame has overlapping or "
                                    "differently oriented row segments");
      }
      if (row->x > cursor) {
        gaps.emplace_back(cursor, row->x);
      }
      cursor = row->x + row->count * sw;
    }
    if (cursor < xh) {
      gaps.emplace_back(cursor, xh);
    }
    std::map<std::pair<int64_t, int64_t>, size_t> current;
    for (const auto &gap : gaps) {
      const auto found = previous.find(gap);
      const size_t index =
          found == previous.end() ? missing.rectangles.size() : found->second;
      if (found == previous.end()) {
        missing.rectangles.push_back(
            {double(gap.first), double(y), double(gap.second), double(y + rh)});
      } else {
        missing.rectangles[index].yh = y + rh;
      }
      current.emplace(gap, index);
    }
    previous = std::move(current);
    result.rows.push_back(
        {"__lhd_rect_row_" + std::to_string(result.rows.size()),
         segments.empty() ? first.site : segments.front()->site, xl, y,
         (xh - xl) / sw, sw, orientation});
  }
  if (routing_gaps) {
    routing_gaps->clear();
    if (!missing.rectangles.empty()) {
      std::vector<Rect> bodies;
      for (const auto &c : original.components) {
        if (c.place.status != Status::FIXED &&
            c.place.status != Status::LOCKED) {
          continue;
        }
        const auto m = technology.macros.find(c.macro);
        if (m == technology.macros.end() || !hard_macro(m->second) ||
            placement_mask(c, technology) != Placement_mask::none) {
          continue;
        }
        const auto pieces = placement_outline(technology, c, original.dbu);
        bodies.insert(bodies.end(), pieces.begin(), pieces.end());
      }
      if (bodies.empty()) {
        *routing_gaps = missing.rectangles;
      } else {
        // Only subtract from inferred missing sites. DEF BLOCKAGES, including
        // any explicit hard rectangle inside a macro, remain authoritative.
        Floorplan inferred;
        inferred.blockages.push_back(missing);
        for (const auto &e :
             placement_exclusions(inferred, original.die, bodies)) {
          routing_gaps->push_back(e.rect);
        }
      }
    }
  }
  if (!missing.rectangles.empty()) {
    result.blockages.push_back(std::move(missing));
  }
  return result;
}
} // namespace livehd::physical
