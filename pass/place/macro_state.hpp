// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/metadata.hpp"

namespace livehd::placement {
struct Macro_pose {
  std::string name, master, orientation;
  double      x_um, y_um;
};

// Absolute physical names are single path components: hierarchy separators can be literal characters in a DEF name.
inline rapidjson::Document macro_state(const std::string& design, const std::vector<Macro_pose>& poses) {
  rapidjson::Document record(rapidjson::kObjectType);
  auto&               a = record.GetAllocator();
  using V               = rapidjson::Value;
  auto string           = [&](const std::string& s) { return V(s.c_str(), s.size(), a); };
  record.AddMember("class", "livehd.placement.state", a);
  record.AddMember("schema_version", 1, a);
  record.AddMember("id", "macro-positions", a);
  record.AddMember("design", string(design), a);
  record.AddMember("automatic_reuse", false, a);
  V templates(rapidjson::kArrayType), t(rapidjson::kObjectType), positions(rapidjson::kArrayType);
  t.AddMember("module", string(design), a);
  for (const auto& pose : poses) {
    V p(rapidjson::kObjectType), subject(rapidjson::kArrayType);
    p.AddMember("id", string(pose.name), a);
    p.AddMember("kind", "position", a);
    subject.PushBack(string(pose.name), a);
    p.AddMember("subject", subject, a);
    p.AddMember("master", string(pose.master), a);
    p.AddMember("frame", "floorplan", a);
    p.AddMember("anchor", "lower_left", a);
    p.AddMember("x_um", pose.x_um, a);
    p.AddMember("y_um", pose.y_um, a);
    p.AddMember("orientation", string(pose.orientation), a);
    positions.PushBack(p, a);
  }
  t.AddMember("hints", positions, a);
  templates.PushBack(t, a);
  record.AddMember("templates", templates, a);
  return record;
}

inline std::vector<Macro_pose> read_macro_state(const metadata::Bundle& input, const std::string& design) {
  std::vector<Macro_pose> result;
  std::set<std::string>   names;
  const auto              string = [](const rapidjson::Value& obj, const char* key) -> std::string {
    if (!obj.IsObject() || !obj.HasMember(key) || !obj[key].IsString() || !obj[key].GetStringLength()) {
      throw std::invalid_argument(std::string("placement state needs a string: ") + key);
    }
    return {obj[key].GetString(), obj[key].GetStringLength()};
  };
  for (const auto* r : input.select("livehd.placement.state", design)) {
    if (!r->HasMember("schema_version") || !(*r)["schema_version"].IsUint() || (*r)["schema_version"].GetUint() != 1
        || string(*r, "design") != design || !r->HasMember("templates") || !(*r)["templates"].IsArray()) {
      throw std::invalid_argument("invalid placement state for " + design);
    }
    for (const auto& t : (*r)["templates"].GetArray()) {
      if (string(t, "module") != design || !t.HasMember("hints") || !t["hints"].IsArray()) {
        throw std::invalid_argument("placement state needs the top module and its macro positions");
      }
      for (const auto& p : t["hints"].GetArray()) {
        if (string(p, "kind") != "position" || string(p, "frame") != "floorplan" || string(p, "anchor") != "lower_left"
            || !p.HasMember("subject") || !p["subject"].IsArray() || p["subject"].Size() != 1 || !p["subject"][0].IsString()
            || !p["subject"][0].GetStringLength()) {
          throw std::invalid_argument("placement state needs one exact macro name and a floorplan lower-left position");
        }
        std::string name(p["subject"][0].GetString(), p["subject"][0].GetStringLength());
        if (!names.insert(name).second) {
          throw std::invalid_argument("duplicate placement state for macro " + name);
        }
        const auto coordinate = [&](const char* key) {
          if (!p.HasMember(key) || !p[key].IsNumber() || !std::isfinite(p[key].GetDouble())) {
            throw std::invalid_argument("invalid placement state coordinate for " + name);
          }
          return p[key].GetDouble();
        };
        result.push_back({name,
                          p.HasMember("master") ? string(p, "master") : "",
                          string(p, "orientation"),
                          coordinate("x_um"),
                          coordinate("y_um")});
      }
    }
  }
  const auto constraints = input.select("livehd.placement.constraints", design);
  if (constraints.size() > 1) {
    throw std::invalid_argument("expected one placement constraints record for " + design);
  }
  if (constraints.empty()) {
    return result;
  }
  const auto& record = *constraints.front();
  const auto  number = [](const rapidjson::Value& value) {
    if (!value.IsNumber() || !std::isfinite(value.GetDouble())) {
      throw std::invalid_argument("placement constraints need finite coordinates");
    }
    return value.GetDouble();
  };
  if (!record.HasMember("schema_version") || record["schema_version"] != 1 || !record.HasMember("macros")
      || !record["macros"].IsArray() || !record.HasMember("dbu_per_um") || number(record["dbu_per_um"]) <= 0) {
    throw std::invalid_argument("invalid placement constraints for " + design);
  }
  const double                                 dbu   = number(record["dbu_per_um"]);
  const auto                                   plans = input.select("livehd.placement.chunk_plan", design);
  std::map<std::string, std::array<double, 2>> origins;
  if (record.HasMember("chunks") && record["chunks"].IsObject() && record["chunks"].HasMember("origins_dbu")) {
    const auto& saved = record["chunks"]["origins_dbu"];
    if (!saved.IsObject()) {
      throw std::invalid_argument("placement constraints need a chunk origins object");
    }
    for (const auto& home : saved.GetObject()) {
      if (!home.value.IsArray() || home.value.Size() != 2) {
        throw std::invalid_argument("placement constraints need a pair of DBU coordinates for each chunk");
      }
      origins.emplace(home.name.GetString(), std::array{number(home.value[0]) / dbu, number(home.value[1]) / dbu});
    }
  }
  if (!plans.empty()) {
    if (plans.size() != 1 || !plans.front()->HasMember("chunks") || !(*plans.front())["chunks"].IsArray()) {
      throw std::invalid_argument("expected one usable placement chunk plan for " + design);
    }
    const auto&  plan     = *plans.front();
    const double plan_dbu = plan.HasMember("dbu_per_um") ? number(plan["dbu_per_um"]) : dbu;
    if (plan_dbu <= 0) {
      throw std::invalid_argument("invalid units in placement chunk plan");
    }
    origins.clear();
    for (const auto& home : plan["chunks"].GetArray()) {
      const auto  id  = string(home, "id");
      const auto* key = home.HasMember("worker_box_dbu") ? "worker_box_dbu" : "box_dbu";
      if (!home.HasMember(key) || !home[key].IsArray() || home[key].Size() != 4) {
        throw std::invalid_argument("missing chunk bounds for " + id);
      }
      origins.emplace(id, std::array{number(home[key][0]) / plan_dbu, number(home[key][1]) / plan_dbu});
    }
  }
  names.clear();
  for (const auto& p : record["macros"].GetArray()) {
    const auto name = string(p, "name");
    if (!names.insert(name).second || string(p, "mode") != "fixed" || !p.HasMember("x_um") || !p.HasMember("y_um")) {
      throw std::invalid_argument("expected one fixed placement constraint for " + name);
    }
    auto       x = number(p["x_um"]), y = number(p["y_um"]);
    const auto frame = string(p, "frame");
    if (frame == "chunk") {
      const auto home  = string(p, "chunk");
      const auto found = origins.find(home);
      if (found == origins.end()) {
        throw std::invalid_argument("placement constraint for " + name + " refers to missing chunk " + home);
      }
      x += found->second[0];
      y += found->second[1];
    } else if (frame != "die") {
      throw std::invalid_argument("unknown placement constraint frame " + frame);
    }
    std::erase_if(result, [&](const Macro_pose& old) { return old.name == name; });
    result.push_back({name, p.HasMember("master") ? string(p, "master") : "", string(p, "orient"), x, y});
  }
  return result;
}
}  // namespace livehd::placement
