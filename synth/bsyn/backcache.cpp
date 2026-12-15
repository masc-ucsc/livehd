// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backcache.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "bsyn_salt.hpp"
#include "core/fnv1a.hpp"
#include "diag.hpp"
#include "pass/tmap/tmap_salt.hpp"
#include "usyn_salt.hpp"

namespace livehd::bsyn {
namespace fs = std::filesystem;
using hash_util::fnv1a64;
Cache::Cache(const Options& options, std::string_view top, const synth::Backsynth_seeds& seeds, std::string_view liberty) {
  if (options.cache_directory.empty()) {
    return;
  }
  // A tie-disabled control must not replay a group recorded by the default search, including unary lanes.
  // Nor may a run with another critical band: its edits fail the other run's acceptance and the replay is lost.
  identity = std::format("bs5 {:016x} {:016x} {:016x} {:016x} {:016x} {:016x} tie={} price={} band={}/{}", kBsynSrcSalt, usyn::kUsynSrcSalt, tmap::kTmapSrcSalt,
                         fnv1a64(liberty), fnv1a64(seeds.recipe), fnv1a64(top), options.tie, options.price_copies, options.strict ? 0.0 : options.critical_band,
                         !options.strict && options.band_passing);
  file = fs::path(options.cache_directory) / std::format("{:016x}.edits", fnv1a64(identity));
}

void Cache::save(const tmap::Match_library& cells, std::span<const Edit> edits, Stats& stats) const {
  if (file.empty() || edits.empty()) {
    return;
  }
  std::ostringstream os;
  os << identity << '\n';
  for (const auto& edit : edits) {
    const auto& r = edit.request;
    if (edit.support.size() != r.variables || edit.structure.empty()) {
      diag::warn("pass.tmap", "backward-cache-binding", "cache")
          .msg("skipping cache write, missing canonical support for {} transaction {}", edit.module, edit.transaction)
          .emit();
      return;
    }
    os << edit.transaction << ' ' << std::quoted(edit.module) << ' ' << std::quoted(edit.structure) << ' ' << r.variables << ' ' << r.truth << ' '
       << edit.companion << ' ' << edit.upstream << ' ' << edit.group << ' ' << edit.share;
    for (auto word : r.high) {
      os << ' ' << word;
    }
    for (const auto& key : edit.support) {
      os << ' ' << std::quoted(key);
    }
    os << ' ' << r.available.size();
    for (const auto& v : r.available) {
      os << ' ' << v.truth;
    }
    os << ' ' << edit.cone.size();
    for (const auto& inst : edit.cone) {
      os << ' ' << std::quoted(inst.name) << ' ' << std::quoted(cells.gate(inst.gate).name);
    }
    os << ' ' << edit.move.size();
    for (const auto& dest : edit.move) {
      os << ' ' << std::quoted(dest.instance) << ' ' << std::quoted(dest.pin);
    }
    os << ' ' << edit.plan.output << ' ' << edit.plan.steps.size();
    for (const auto& step : edit.plan.steps) {
      os << ' ' << std::quoted(cells.gate(step.gate).name);
      for (auto pin : step.inputs) {
        os << ' ' << pin;
      }
    }
    os << ' ' << std::quoted(edit.pair ? edit.pair->name : std::string{});
    if (edit.pair) {
      os << ' ' << edit.binding.first;
      for (auto pin : edit.binding.inputs) {
        os << ' ' << pin;
      }
    }
    if (edit.cross) {
      const auto& x = *edit.cross;
      os << " cross " << std::quoted(x.parent) << ' ' << (x.writes_source ? "write" : "read") << ' ' << std::quoted(x.source) << ' ' << std::quoted(x.structure)
         << ' ' << std::quoted(x.route) << " write " << std::quoted(edit.module) << ' ' << std::quoted(x.input) << ' ' << x.ports << ' ' << x.wrappers.size();
      for (const auto& name : x.wrappers) {
        os << ' ' << std::quoted(name);
      }
    }
    os << '\n';
  }
  auto text = os.str();
  auto tmp = file.string() + ".tmp";
  std::error_code ec;
  fs::create_directories(file.parent_path(), ec);
  if (!ec) {
    std::ofstream out(tmp);
    out << text << fnv1a64(text) << '\n';
    out.close();
    if (out) {
      fs::rename(tmp, file, ec);
      if (!ec) {
        stats.stored = static_cast<unsigned>(edits.size());
        return;
      }
    }
  }
  diag::warn("pass.tmap", "backward-cache-write", "io").msg("cannot write transaction cache {}", file.string()).emit();
}

std::vector<Edit> Cache::load(const tmap::Match_library& cells, const std::vector<tmap::Paired_cell>& pairs) const {
  std::error_code ec;
  if (file.empty() || fs::file_size(file, ec) > (16u << 20) || ec) {
    return {};
  }
  std::ifstream stream(file);
  std::string bytes((std::istreambuf_iterator<char>(stream)), {});
  if (!bytes.starts_with(identity + "\n") || !bytes.ends_with('\n')) {
    return {};
  }
  const auto split = bytes.rfind('\n', bytes.size() - 2);
  if (split == std::string::npos || bytes.substr(split + 1) != std::to_string(fnv1a64(std::string_view(bytes).substr(0, split + 1))) + "\n") {
    return {};
  }
  std::map<std::string, uint32_t> ids;
  for (uint32_t g = 0; g < cells.size(); ++g) {
    ids.emplace(cells.gate(g).name, g);
  }
  std::vector<Edit> result;
  std::istringstream is(bytes.substr(identity.size() + 1, split - identity.size()));
  std::string row;
  while (std::getline(is, row)) {
    std::istringstream line(row);
    Edit edit;
    auto& r = edit.request;
    if (!(line >> edit.transaction >> std::quoted(edit.module) >> std::quoted(edit.structure) >> r.variables >> r.truth >> edit.companion >> edit.upstream
          >> edit.group >> edit.share)
        || !r.variables || r.variables > tmap::kMaxGatePins || edit.transaction > 100000
        || (!result.empty() && edit.transaction <= result.back().transaction)) {
      return {};
    }
    if (r.variables > tmap::kMaxLeaves) {
      r.high.resize((1u << (r.variables - tmap::kMaxLeaves)) - 1);
      for (auto& word : r.high) {
        line >> word;
      }
    }
    edit.support.resize(r.variables);
    for (auto& key : edit.support) {
      line >> std::quoted(key);
    }
    const auto count = [&](size_t bound) {
      size_t n = 0;
      if (!(line >> n) || n > bound) {
        line.setstate(std::ios::failbit);
        return size_t(0);
      }
      return n;
    };
    r.available.resize(count(16));
    for (auto& value : r.available) {
      line >> value.truth;
    }
    edit.cone.resize(count(8));
    for (auto& inst : edit.cone) {
      std::string type;
      if (!(line >> std::quoted(inst.name) >> std::quoted(type)) || !ids.contains(type)) {
        return {};
      }
      inst.gate = ids.at(type);
    }
    edit.move.resize(count(65536));
    for (auto& reader : edit.move) {
      line >> std::quoted(reader.instance) >> std::quoted(reader.pin);
    }
    line >> edit.plan.output;
    edit.plan.steps.resize(count(16));
    for (auto& step : edit.plan.steps) {
      std::string type;
      if (!(line >> std::quoted(type)) || !ids.contains(type)) {
        return {};
      }
      step.gate = ids.at(type);
      step.inputs.resize(cells.gate(step.gate).pins);
      for (auto& pin : step.inputs) {
        line >> pin;
      }
    }
    std::string master;
    if (!(line >> std::quoted(master))) {
      return {};
    }
    if (!master.empty()) {
      auto it = std::ranges::find(pairs, master, &tmap::Paired_cell::name);
      if (it == pairs.end()) {
        continue;
      }
      edit.pair = *it;
      line >> edit.binding.first;
      edit.binding.inputs.resize(it->inputs.size());
      for (auto& pin : edit.binding.inputs) {
        line >> pin;
      }
    } else if (!verify(r, cells, edit.plan)) {
      return {};
    }
    if (line && line.peek() == ' ') {
      auto& x = edit.cross.emplace();
      std::string tag, access, write, consumer;
      if (!(line >> tag >> std::quoted(x.parent) >> access >> std::quoted(x.source) >> std::quoted(x.structure) >> std::quoted(x.route) >> write
            >> std::quoted(consumer) >> std::quoted(x.input) >> x.ports)
          || tag != "cross" || (access != "write" && access != "read") || write != "write" || consumer != edit.module || x.source == consumer
          || x.structure.empty()) {
        return {};
      }
      x.wrappers.resize(count(128));
      for (auto& name : x.wrappers) {
        if (!(line >> std::quoted(name))) {
          return {};
        }
      }
      x.writes_source = access == "write";
    }
    if (!line || edit.cone.empty() || r.available.size() < r.variables || line.peek() != std::char_traits<char>::eof()) {
      return {};
    }
    result.push_back(std::move(edit));
  }
  return result;
}
}  // namespace livehd::bsyn
