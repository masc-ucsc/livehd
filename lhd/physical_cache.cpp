// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "physical_cache.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>

#include "file_utils.hpp"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace lhd {
namespace fs = std::filesystem;

std::string physical_file_digest(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error("cannot read physical cache input: " + path.string());
  }
  llvm::SHA256 hash;
  std::array<char, 65536> bytes;
  while (input.read(bytes.data(), bytes.size()) || input.gcount() > 0) {
    hash.update(llvm::StringRef(bytes.data(), input.gcount()));
  }
  if (input.bad()) {
    throw std::runtime_error("incomplete physical cache input: " + path.string());
  }
  return llvm::toHex(hash.final(), /*LowerCase=*/true);
}

namespace {
using Inventory = std::map<std::string, std::string>;
constexpr std::array kOptionalRouteArtifacts{"worst_path.txt", "worst_path_timing.tsv", "rc_fallback.tsv", "clock_audit.json",
                                             "post_size.json", "post_hold.json",        "si.json"};
constexpr std::array kPlaceArtifacts{"out.def",
                                     // Area search can restore a different row grid and clock tree
                                     // than the last trial. Keep its legalizer checkpoints together.
                                     "final/input.def",
                                     "final/out.def",
                                     "route_timing.tsv",
                                     "metadata.json",
                                     "macro/metadata.json",
                                     "macro_seed.json",
                                     "macro_handoff.json",
                                     "macro/macro_seed.json",
                                     "macro/macro_handoff.json",
                                     "macro/explore.json",
                                     "qor.json",
                                     "preroute.json",
                                     "power_grid.json",
                                     "pcrs_clock.json",
                                     "pcrs_clock.sdc",
                                     "io_resynth.json",
                                     "memory_proxies.lef",
                                     "magnet.json",
                                     "macro_animation.html",
                                     "macro/gp_history.json",
                                     "macro/gp_history.jsonl",
                                     "macro/fixed.def",
                                     "route_options.json",
                                     "sat_route_grid.json",
                                     "sat_route_guard.json"};

Inventory inventory(const fs::path& directory) {
  Inventory result;
  for (const auto& entry : fs::recursive_directory_iterator(directory)) {
    if (entry.is_symlink()) {
      throw std::runtime_error("symlink in physical cache generation");
    }
    if (entry.is_regular_file()) {
      result.emplace(entry.path().lexically_relative(directory).generic_string(), physical_file_digest(entry.path()));
    }
  }
  return result;
}

// The compile cache materializes the graph closure without the library's
// ownership ledger. That ledger describes which designs may prune a module,
// never the module's logic. Neither do the names of deleted modules. Every
// trial of a core search leaves some, and the next run has fewer trials.
// Keep the artifact and dependency inventories exact.
Inventory compiled_inventory(const fs::path& directory) {
  auto files = inventory(directory);
  files.erase("lhd_owners.json");
  if (const auto modules = files.find("library.txt"); modules != files.end()) {
    std::ifstream input(directory / modules->first);
    llvm::SHA256 hash;
    for (std::string line; std::getline(input, line);) {
      if (!line.starts_with("graph_io_deleted ")) {
        hash.update(line + '\n');
      }
    }
    modules->second = llvm::toHex(hash.final(), /*LowerCase=*/true);
  }
  return files;
}

Inventory dependencies(const std::vector<std::string>& paths) {
  Inventory result;
  for (const auto& path : paths) {
    result.emplace(path, physical_file_digest(path));
  }
  return result;
}

bool matches(const rapidjson::Value& object, const Inventory& files) {
  if (!object.IsObject() || object.MemberCount() != files.size()) {
    return false;
  }
  for (const auto& [name, hash] : files) {
    const auto found = object.FindMember(name.c_str());
    if (found == object.MemberEnd() || !found->value.IsString() || hash != found->value.GetString()) {
      return false;
    }
  }
  return true;
}

void write_inventory(rapidjson::Writer<rapidjson::StringBuffer>& writer, const Inventory& files) {
  writer.StartObject();
  for (const auto& [path, hash] : files) {
    writer.Key(path.c_str());
    writer.String(hash.c_str());
  }
  writer.EndObject();
}

void copy_tree(const fs::path& source, const fs::path& destination) {
  fs::create_directories(destination);
  for (const auto& entry : fs::recursive_directory_iterator(source)) {
    const auto target = destination / entry.path().lexically_relative(source);
    if (entry.is_directory()) {
      fs::create_directories(target);
    } else if (entry.is_regular_file() && !entry.is_symlink()) {
      fs::create_directories(target.parent_path());
      fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing);
    } else {
      throw std::runtime_error("unsupported physical cache artifact");
    }
  }
}
}  // namespace

Routed_trial::Routed_trial(const fs::path& workdir) : workdir_(fs::absolute(workdir).lexically_normal()) {
  auto temp = (workdir_ / ".routed.XXXXXX").string();
  if (!::mkdtemp(temp.data())) {
    throw std::system_error(errno, std::generic_category(), "saving the routed core search point");
  }
  staging_ = temp;
}

Routed_trial::~Routed_trial() {
  std::error_code ec;
  fs::remove_all(staging_, ec);
}

void Routed_trial::save(bool steps, const std::vector<std::string>& outputs) {
  // Save entire generated directories. An optional file created by a
  // losing attempt must not survive alongside the selected route.
  const auto tree = [&](const fs::path& path) {
    if (fs::is_directory(path) && !fs::is_symlink(path)) {
      fs::copy(path, staging_ / ("tree" + std::to_string(trees_.size())), fs::copy_options::recursive | fs::copy_options::copy_symlinks);
      trees_.push_back(path);
    }
  };
  const auto synth = workdir_ / "synth";
  for (auto name : {"lg", "net", "place", "route"}) {
    tree(synth / name);
  }
  // The completed generation must match the files, or the next run places again.
  tree(workdir_ / "physical_cache");
  if (steps) {
    tree(workdir_ / "steps");
  }
  // Keep individual reports and explicit emits with their DEF. Leave
  // other caches, learning history, logs and the invocation manifest in place.
  std::set<fs::path> files;
  // The mapper's search report, which a restart reads back and no output names.
  if (const auto report = synth / "qor.json.bsyn.json"; fs::is_regular_file(report)) {
    files.insert(report);
  }
  for (const auto& output : outputs) {
    const auto path = fs::absolute(output).lexically_normal();
    if (path == workdir_ / "place_calibration.json" || path == workdir_ / "place_lessons.json" || path == synth / "manifest.json") {
      continue;
    }
    const auto inside = [&](const fs::path& root) {
      const auto rel = path.lexically_relative(root);
      return !rel.empty() && *rel.begin() != "..";
    };
    if (std::ranges::any_of(trees_, inside)) {
      continue;
    }
    if (fs::is_regular_file(path)) {
      files.insert(path);
      continue;
    }
    // A Verilog directory names its files in its manifest.
    if (fs::is_directory(path) && path != synth && fs::is_regular_file(path / "manifest.json")) {
      const auto text = livehd::file_utils::read_file((path / "manifest.json").string());
      rapidjson::Document manifest;
      if (text) {
        manifest.Parse(text->c_str());
      }
      if (text && !manifest.HasParseError() && manifest.IsObject() && manifest.HasMember("units") && manifest["units"].IsArray()) {
        files.insert(path / "manifest.json");
        for (const auto& unit : manifest["units"].GetArray()) {
          if (!unit.IsObject() || !unit.HasMember("file") || !unit["file"].IsString()) {
            continue;
          }
          const auto file = path / unit["file"].GetString();
          for (const auto& candidate : {file, fs::path(file.string() + ".map")}) {
            if (fs::is_regular_file(candidate)) {
              files.insert(candidate);
            }
          }
        }
      }
    }
    if (fs::is_directory(path) && fs::is_regular_file(path / "library.txt")) {
      // An explicit graph output can share a directory with unrelated
      // files (even the workdir). Save only the graph files.
      files.insert(path / "library.txt");
      if (fs::is_regular_file(path / "srcmap.txt")) {
        files.insert(path / "srcmap.txt");
      }
      for (const auto& entry : fs::directory_iterator(path)) {
        if (entry.is_directory() && !entry.is_symlink() && entry.path().filename().string().starts_with("graph_")) {
          for (const auto& file : fs::directory_iterator(entry)) {
            if (file.is_regular_file() && !file.is_symlink()) {
              files.insert(file.path());
            }
          }
        }
      }
    }
  }
  for (const auto& path : files) {
    fs::copy_file(path, staging_ / ("file" + std::to_string(files_.size())));
    files_.push_back(path);
  }
}

void Routed_trial::restore() const {
  for (size_t i = 0; i < trees_.size(); ++i) {
    const auto& path = trees_[i];
    const auto suffix = std::to_string(i);
    const auto old = staging_ / ("discard" + suffix);
    if (fs::exists(path)) {
      fs::rename(path, old);
    }
    std::error_code ec;
    fs::rename(staging_ / ("tree" + suffix), path, ec);
    if (ec) {
      if (fs::exists(old)) {
        fs::rename(old, path);
      }
      throw std::system_error(ec, "restoring the routed core search point");
    }
  }
  for (size_t i = 0; i < files_.size(); ++i) {
    fs::create_directories(files_[i].parent_path());
    fs::copy_file(staging_ / ("file" + std::to_string(i)), files_[i], fs::copy_options::overwrite_existing);
  }
}

std::string physical_design_digest(const fs::path& compiled) {
  rapidjson::StringBuffer bytes;
  rapidjson::Writer<rapidjson::StringBuffer> writer(bytes);
  write_inventory(writer, compiled_inventory(compiled));
  llvm::SHA256 hash;
  hash.update(llvm::StringRef(bytes.GetString(), bytes.GetSize()));
  return llvm::toHex(hash.final(), /*LowerCase=*/true);
}

Physical_cache::Physical_cache(fs::path directory, fs::path compiled, std::string descriptor, std::vector<std::string> dependencies)
    : directory_(std::move(directory)), compiled_(std::move(compiled)), descriptor_(std::move(descriptor)), dependencies_(std::move(dependencies)) {}

bool Physical_cache::restore(const fs::path& net, const fs::path& place, const fs::path& route, const fs::path& record) {
  reason_ = "no completed generation";
  try {
    std::ifstream input(directory_ / "manifest.json");
    if (!input) {
      return false;
    }
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    rapidjson::Document manifest;
    manifest.Parse(text.c_str());
    reason_ = "incompatible or incomplete generation";
    if (manifest.HasParseError() || !manifest.IsObject() || !manifest.HasMember("schema") || !manifest["schema"].IsInt() || manifest["schema"].GetInt() != 1
        || !manifest.HasMember("descriptor") || !manifest["descriptor"].IsString() || manifest["descriptor"].GetString() != descriptor_
        || !manifest.HasMember("compiled") || !manifest.HasMember("dependencies") || !manifest.HasMember("generated") || !manifest.HasMember("artifacts")) {
      return false;
    }
    reason_ = "compiled design changed";
    if (!matches(manifest["compiled"], compiled_inventory(compiled_))) {
      return false;
    }
    reason_ = "technology or timing inputs changed";
    if (!matches(manifest["dependencies"], dependencies(dependencies_)) || !matches(manifest["generated"], dependencies(generated_))) {
      return false;
    }
    reason_ = "damaged physical generation";
    const auto artifacts = directory_ / "artifacts";
    if (!matches(manifest["artifacts"], inventory(artifacts)) || !fs::is_regular_file(artifacts / "net/library.txt")
        || !fs::is_regular_file(artifacts / "place/out.def") || !fs::is_regular_file(artifacts / "place/qor.json")
        || (!route.empty() && !fs::is_regular_file(artifacts / "route/routed.def"))) {
      return false;
    }
    // Validate the complete generation before replacing any destination file.
    // Optional reports absent from this generation must not survive from a
    // different placement in the same workdir (e.g. pre-routing now disabled).
    for (const auto* name : kPlaceArtifacts) {
      if (!fs::exists(artifacts / "place" / name)) {
        fs::remove(place / name);
      }
    }
    fs::remove_all(net);
    copy_tree(artifacts / "net", net);
    copy_tree(artifacts / "place", place);
    if (!route.empty()) {
      for (const auto* optional : kOptionalRouteArtifacts) {
        if (!fs::exists(artifacts / "route" / optional)) {
          fs::remove(route / optional);
        }
      }
      copy_tree(artifacts / "route", route);
    }
    if (!record.empty() && manifest["artifacts"].HasMember("physical_record.json")
        && (!fs::is_regular_file(record) || physical_file_digest(record) != manifest["artifacts"]["physical_record.json"].GetString())) {
      fs::create_directories(record.parent_path());
      const auto bytes = livehd::file_utils::read_file((artifacts / "physical_record.json").string());
      if (!bytes || livehd::file_utils::write_file_atomic(record.string(), *bytes)) {
        reason_ = "cannot restore physical record";
        return false;
      }
    }
    reason_ = "completed repaired state restored";
    return true;
  } catch (const std::exception& error) {
    reason_ = error.what();
    return false;
  }
}

fs::path Physical_cache::placement_hint(fs::path* clock_report) const {
  if (clock_report) {
    clock_report->clear();
  }
  try {
    std::ifstream input(directory_ / "manifest.json");
    if (!input) {
      return {};
    }
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    rapidjson::Document manifest;
    manifest.Parse(text.c_str());
    if (manifest.HasParseError() || !manifest.IsObject() || !manifest.HasMember("schema") || !manifest["schema"].IsInt() || manifest["schema"].GetInt() != 1
        || !manifest.HasMember("descriptor") || !manifest["descriptor"].IsString() || manifest["descriptor"].GetString() != descriptor_
        || !manifest.HasMember("dependencies") || !matches(manifest["dependencies"], dependencies(dependencies_)) || !manifest.HasMember("artifacts")
        || !manifest["artifacts"].IsObject()) {
      return {};
    }
    const auto verified = [&](const char* artifact) -> fs::path {
      const auto found = manifest["artifacts"].FindMember(artifact);
      const auto path = directory_ / "artifacts" / artifact;
      if (found == manifest["artifacts"].MemberEnd() || !found->value.IsString() || fs::is_symlink(path) || !fs::is_regular_file(path)
          || physical_file_digest(path) != found->value.GetString()) {
        return {};
      }
      return path;
    };
    const auto path = verified("place/out.def");
    if (clock_report && !path.empty()) {
      *clock_report = verified("place/pcrs_clock.json");
    }
    return path;
  } catch (const std::exception&) {
    // Hints are optional: a damaged or stale artifact never blocks a fresh run.
    return {};
  }
}

void Physical_cache::publish(const fs::path& net, const fs::path& place, const fs::path& route, const fs::path& record) {
  if (directory_.has_parent_path()) {
    fs::create_directories(directory_.parent_path());
  }
  auto temp = directory_.string() + ".pending.XXXXXX";
  if (::mkdtemp(temp.data()) == nullptr) {
    throw std::system_error(errno, std::generic_category(), "creating staging directory for physical cache");
  }
  struct Staging {
    fs::path path;
    ~Staging() {
      std::error_code cleanup;
      fs::remove_all(path, cleanup);
    }
  } staging{temp};
  const auto& pending = staging.path;
  fs::create_directories(pending / "artifacts/place");
  copy_tree(net, pending / "artifacts/net");
  if (!record.empty()) {
    fs::copy_file(record, pending / "artifacts/physical_record.json");
  }
  if (!route.empty()) {
    fs::create_directories(pending / "artifacts/route");
    for (const auto* file : {"routed.def", "feedback.tsv", "findings.tsv", "stats.json"}) {
      fs::copy_file(route / file, pending / "artifacts/route" / file);
    }
    for (const auto* file : kOptionalRouteArtifacts) {
      if (fs::is_regular_file(route / file)) {
        fs::copy_file(route / file, pending / "artifacts/route" / file);
      }
    }
  }
  for (const auto* name : kPlaceArtifacts) {
    if (fs::is_regular_file(place / name)) {
      fs::create_directories((pending / "artifacts/place" / name).parent_path());
      fs::copy_file(place / name, pending / "artifacts/place" / name);
    }
  }
  const auto artifacts = inventory(pending / "artifacts");
  if (!artifacts.contains("net/library.txt") || !artifacts.contains("place/out.def") || !artifacts.contains("place/qor.json")) {
    throw std::runtime_error("incomplete final physical state");
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartObject();
  writer.Key("schema");
  writer.Int(1);
  writer.Key("descriptor");
  writer.String(descriptor_.c_str());
  writer.Key("compiled");
  write_inventory(writer, compiled_inventory(compiled_));
  writer.Key("dependencies");
  write_inventory(writer, dependencies(dependencies_));
  writer.Key("generated");
  write_inventory(writer, dependencies(generated_));
  writer.Key("artifacts");
  write_inventory(writer, artifacts);
  writer.EndObject();
  const auto manifest = std::string(buffer.GetString(), buffer.GetSize()) + '\n';
  if (const auto error = livehd::file_utils::write_file_atomic((pending / "manifest.json").string(), manifest); error) {
    throw std::system_error(error, "publishing physical cache manifest");
  }
  livehd::file_utils::replace_dir_atomic(pending, directory_);
}

}  // namespace lhd
