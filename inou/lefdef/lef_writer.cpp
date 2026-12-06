// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lef_writer.hpp"

#include <format>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace livehd::physical {
namespace {
// Exact decimal microns: every LEF DATABASE MICRONS value (100..20000) divides
// a power of ten, so v DBU is v * scale / unit with `digits` decimals.
class Microns {
public:
  Microns(int64_t dbu, const std::string& where) : dbu_(dbu), where_(where) {
    int64_t unit = 1;
    for (int digits = 0; dbu > 0 && digits <= 9; ++digits, unit *= 10) {
      if (unit % dbu == 0) {
        scale_  = unit / dbu;
        unit_   = unit;
        digits_ = size_t(digits);
        return;
      }
    }
    throw std::invalid_argument("LEF writer: DBU " + std::to_string(dbu) + " has no exact decimal micron form");
  }
  std::string operator()(double microns) const {
    const auto value = rounded_dbu(microns * dbu_, 1e-6);
    if (!value) {
      throw std::invalid_argument(where_ + ": coordinate " + std::format("{}", microns) + " is not an integral DBU");
    }
    const auto scaled    = *value * scale_;
    const auto magnitude = scaled < 0 ? -scaled : scaled;
    auto       text      = std::string(scaled < 0 ? "-" : "") + std::to_string(magnitude / unit_);
    if (const auto fraction = magnitude % unit_) {
      auto digits = std::to_string(fraction);
      digits.insert(0, digits_ - digits.size(), '0');
      digits.erase(digits.find_last_not_of('0') + 1);
      text += "." + digits;
    }
    return text;
  }
  void        set_where(const std::string& where) { where_ = where; }
  const auto& where() const { return where_; }

private:
  int64_t     dbu_, scale_ = 1, unit_ = 1;
  size_t      digits_ = 0;
  std::string where_;
};
// LEF words: nonempty, single-space separated, free of statement and comment
// delimiters. Names (macro, pin, layer, site) are one word.
const std::string& lef_text(const std::string& text, bool name, const std::string& where) {
  bool ok = !text.empty() && text.front() != ' ' && text.back() != ' ' && text.find("  ") == std::string::npos;
  for (char ch : text) {
    ok = ok && ch != ';' && ch != '"' && ch != '#' && ch != '\n' && ch != '\r' && ch != '\t' && !(name && ch == ' ');
  }
  if (!ok) {
    throw std::invalid_argument(where + ": '" + text + "' is not a LEF " + (name ? "name" : "keyword"));
  }
  return text;
}
void write_rects(std::string& out, std::span<const Shape> shapes, const Microns& um, std::string_view indent, bool obstruction,
                 const Polygon_projections& polygons, size_t offset = 0, const std::map<size_t, Rect>& lines = {}) {
  const Shape* previous = nullptr;
  for (size_t i = 0; i < shapes.size(); ++i) {
    const auto& shape = shapes[i];
    const auto  poly  = polygons.find(offset + i);
    const auto  line  = lines.find(offset + i);
    if (poly != polygons.end()) {
      const auto& [pieces, vertices] = poly->second;
      if (pieces == 0 || pieces > shapes.size() - i) {
        throw std::invalid_argument(um.where() + ": invalid projected LEF polygon range");
      }
      i += pieces - 1;
      if (vertices.empty()) {
        continue;
      }
    }
    const auto& r = line == lines.end() ? shape.rect : line->second;
    if (poly == polygons.end() && (r.xl > r.xh || r.yl > r.yh || (obstruction && r.empty() && line == lines.end()))) {
      throw std::invalid_argument(um.where() + ": degenerate rectangle on " + shape.layer);
    }
    if (!previous || previous->layer != shape.layer || previous->obstruction_rule != shape.obstruction_rule) {
      previous          = &shape;
      out              += std::string(indent) + "LAYER " + lef_text(shape.layer, true, um.where());
      const auto& rule  = shape.obstruction_rule;
      if (!obstruction && rule.except_pg_net) {
        throw std::invalid_argument(um.where() + ": EXCEPTPGNET on pin geometry");
      }
      if (rule.except_pg_net) {
        out += " EXCEPTPGNET";
      }
      if (rule.kind != Obstruction_rule::layer_default) {
        if (!(rule.microns >= 0)) {
          throw std::invalid_argument(um.where() + ": negative layer rule");
        }
        out += (rule.has_spacing() ? " SPACING " : " DESIGNRULEWIDTH ") + um(rule.microns);
      }
      out += " ;\n";
    }
    const auto mask = shape.obstruction_rule.mask;
    out             += std::string(indent) + (poly == polygons.end() ? "  RECT " : "  POLYGON ");
    if (mask) {
      out += "MASK " + std::to_string(mask) + " ";
    }
    if (poly == polygons.end()) {
      out += um(r.xl) + " " + um(r.yl) + " " + um(r.xh) + " " + um(r.yh) + " ";
    } else {
      for (const auto& [x, y] : poly->second.vertices) {
        out += um(x) + " " + um(y) + " ";
      }
    }
    out += ";\n";
  }
}
}  // namespace
std::string write_lef_macros(const std::map<std::string, Macro>& macros, int64_t dbu) {
  Microns     um(dbu, "LEF writer");
  std::string out = "VERSION 5.8 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n";
  std::map<std::pair<std::string, std::string>, std::string> definitions;
  for (const auto& [name, macro] : macros) {
    for (const auto& p : macro.properties) {
      const std::string type    = p.type == 'I' ? "INTEGER" : p.type == 'R' ? "REAL" : "STRING";
      const auto [it, inserted] = definitions.emplace(std::pair{"MACRO", lef_text(p.name, true, name)}, type);
      if (!inserted && it->second != type) {
        throw std::invalid_argument("conflicting LEF property type: " + p.name);
      }
    }
    if (std::ranges::any_of(macro.pins, [](const auto& pin) { return pin.second.must_join_all_ports; })) {
      definitions[{"PIN", "LEF58_MUSTJOINALLPORTS"}] = "STRING";
    }
  }
  if (!definitions.empty()) {
    out += "PROPERTYDEFINITIONS\n";
    for (const auto& [key, type] : definitions) {
      out += "  " + key.first + " " + key.second + " " + type + " ;\n";
    }
    out += "END PROPERTYDEFINITIONS\n";
  }
  for (const auto& [name, m] : macros) {
    um.set_where("LEF macro " + name);
    lef_text(name, true, um.where());
    if (!m.conservative_obstructions.empty()) {
      throw std::invalid_argument(um.where() + ": polygon obstructions have no rectangular LEF form");
    }
    std::set<std::string> obstruction_layers;
    for (const auto& shape : m.obstructions) {
      obstruction_layers.insert(shape.layer);
    }
    if (obstruction_layers != m.blocked_layers) {
      throw std::invalid_argument(um.where() + ": OBS layers must match the obstruction rectangles");
    }
    if (m.has_size && (!(m.width > 0) || !(m.height > 0))) {
      throw std::invalid_argument(um.where() + ": SIZE must be positive");
    }
    out += "MACRO " + name + "\n";
    const auto& klass  = m.base_class ? *m.base_class : m.klass;
    if (!klass.empty()) {
      out += "  CLASS " + lef_text(klass, false, um.where()) + " ;\n";
    }
    if (m.fixed_mask) {
      out += "  FIXEDMASK ;\n";
    }
    out += "  ORIGIN " + um(m.origin_x) + " " + um(m.origin_y) + " ;\n";
    if (m.has_size) {
      out += "  SIZE " + um(m.width) + " BY " + um(m.height) + " ;\n";
    }
    if (!m.eeq.empty()) {
      out += "  EEQ " + lef_text(m.eeq, true, um.where()) + " ;\n";
    }
    for (const auto& p : m.properties) {
      out += "  PROPERTY " + p.name + " ";
      if (p.type == 'I' || p.type == 'R') {
        out += lef_text(p.value, true, um.where());
      } else {
        // The reader drops one backslash before any character of a quoted string.
        out += '"';
        for (const char ch : p.value) {
          if (ch == '"' || ch == '\\') {
            out += '\\';
          }
          out += ch;
        }
        out += '"';
      }
      out += " ;\n";
    }
    if (m.symmetry_x || m.symmetry_y || m.symmetry_r90) {
      out += std::string("  SYMMETRY") + (m.symmetry_x ? " X" : "") + (m.symmetry_y ? " Y" : "") + (m.symmetry_r90 ? " R90" : "")
             + " ;\n";
    }
    if (!m.site.empty()) {
      out += "  SITE " + lef_text(m.site, true, um.where()) + " ;\n";
    }
    for (const auto& [pin_name, pin] : m.pins) {
      lef_text(pin_name, true, um.where());
      out += "  PIN " + pin_name + "\n";
      if (!pin.direction.empty()) {
        out += "    DIRECTION " + lef_text(pin.direction, false, um.where()) + (pin.tristate ? " TRISTATE" : "") + " ;\n";
      }
      if (!pin.use.empty()) {
        out += "    USE " + lef_text(pin.use, true, um.where()) + " ;\n";
      }
      if (!pin.shape.empty()) {
        out += "    SHAPE " + lef_text(pin.shape, true, um.where()) + " ;\n";
      }
      for (const auto& [oxide, values] : pin.antenna) {
        if (!oxide.empty()) {
          out += "    ANTENNAMODEL " + lef_text(oxide, true, um.where()) + " ;\n";
        }
        for (const auto& v : values) {
          if (!std::isfinite(v.value) || v.value < 0) {
            throw std::invalid_argument(um.where() + ": invalid pin antenna value");
          }
          out += "    " + lef_text(v.keyword, true, um.where()) + " " + std::format("{}", v.value);
          if (!v.layer.empty()) {
            out += " LAYER " + lef_text(v.layer, true, um.where());
          }
          out += " ;\n";
        }
      }
      if (pin.must_join_all_ports) {
        out += "    PROPERTY LEF58_MUSTJOINALLPORTS \"MUSTJOINALLPORTS ;\" ;\n";
      }
      for (size_t i = 0; i < pin.port_count(); ++i) {
        out += "    PORT\n";
        if (!pin.ports.empty() && !pin.ports[i].klass.empty()) {
          out += "      CLASS " + lef_text(pin.ports[i].klass, true, um.where()) + " ;\n";
        }
        write_rects(out, pin.port_shapes(i), um, "      ", false, pin.polygons, pin.ports.empty() ? 0 : pin.ports[i].first_shape);
        out += "    END\n";
      }
      out += "  END " + pin_name + "\n";
    }
    if (!m.obstructions.empty()) {
      std::string obs;
      write_rects(obs, m.obstructions, um, "    ", true, m.obstruction_polygons, 0, m.line_obstructions);
      if (!obs.empty()) {
        out += "  OBS\n" + obs + "  END\n";
      }
    }
    out += "END " + name + "\n";
  }
  out += "END LIBRARY\n";
  return out;
}
}  // namespace livehd::physical
