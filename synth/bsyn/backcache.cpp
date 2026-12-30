// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backcache.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>

#include "bsyn_salt.hpp"
#include "core/fnv1a.hpp"
#include "diag.hpp"
#include "pass/tmap/tmap_salt.hpp"
#include "synth/xag/xag_salt.hpp"

namespace livehd::bsyn {
namespace fs = std::filesystem;
using hash_util::fnv1a64;
Replay_timing Replay_timing::capture(Timer& timer, const Score& score) {
  Replay_timing result;
  auto& engine = timer.timing.engine();
  const auto trace = engine.worst_path();
  if (!std::isfinite(score.worst) || score.unresolved || score.unclocked || score.cuts || score.unsupported || trace.empty()
      || !engine.endpoint_path_covers_worst(trace.back().pin) || engine.endpoint_setup_slack(trace.back().pin) != score.worst) {
    return result;
  }
  result.worst = score.worst;
  result.constraints = fnv1a64(timer.in.sdc_text);
  for (const auto& [clock, period] : timer.in.setup_periods) {
    result.constraints = fnv1a64(std::format(" {}={}", clock, period), result.constraints);
  }
  // The score is ordered by endpoint name. Include the finite launch-group
  // and transition masks so equal counts cannot hide a lost timed check.
  auto coverage = hash_util::kFnv1a64_offset;
  for (const auto& [name, e] : score.endpoints) {
    coverage = fnv1a64(name, coverage);
    coverage = fnv1a64(std::isfinite(e.setup) ? "S" : "-", coverage);
    coverage = fnv1a64(std::isfinite(e.hold) ? "H" : "-", coverage);
    for (size_t i = 0; i < e.arrivals.size(); ++i) {
      coverage = fnv1a64(std::isfinite(e.arrivals[i]) && std::isfinite(e.required[i]) ? "1" : "0", coverage);
    }
    coverage = fnv1a64("|", coverage);
  }
  result.coverage = coverage;
  const auto& bound = timer.timing.bound();
  const auto& nl = *bound.netlist;
  auto path = fnv1a64(engine.endpoint_clock(trace.back().pin));
  for (const auto& point : trace) {
    const auto cell = nl.cell_of(point.pin);
    std::string_view name;
    if (bound.cell_node[cell].is_valid()) {
      name = bound.name(cell);
    } else {
      const auto& ports = nl.ports();
      const auto it = std::ranges::find(ports, cell, &fast::Port::cell);
      if (it == ports.end()) {
        return {};
      }
      name = it->name;
    }
    if (name.empty()) {
      return {};
    }
    path = fnv1a64(std::format("|{}:{}:{}:{}", name, nl.types().type(nl.type_of(cell)).name, nl.pin_type(point.pin).name, point.transition), path);
  }
  result.path = path;
  return result;
}

std::map<std::string, float, std::less<>> Replay_timing::region_slack(Timer& timer) {
  const auto& b = timer.timing.bound();
  const auto& nl = *b.netlist;
  const auto& engine = timer.timing.engine();
  // Cells of one color are mostly contiguous: look up the definition name once per run of cells.
  std::map<std::string, float, std::less<>> result;
  const void* last = nullptr;
  float* worst = nullptr;
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    if (b.cell_node[c].is_invalid()) {
      continue;
    }
    float slack = std::numeric_limits<float>::infinity();
    for (auto pin = nl.first_pin(c); pin < nl.first_pin(c + 1); ++pin) {
      if (nl.is_driver(pin)) {
        slack = std::min(slack, engine.slack(pin));
      }
    }
    if (!std::isfinite(slack)) {
      continue;
    }
    const auto* graph = b.cell_node[c].get_graph();
    if (graph != last) {
      last = graph;
      worst = &result.try_emplace(std::string(graph->get_name()), slack).first->second;
    }
    *worst = std::min(*worst, slack);
  }
  return result;
}

std::string_view Replay_timing::compare(const Replay_timing& now) const {
  if (!path || !now.path || coverage != now.coverage) {
    return "coverage";
  }
  if (constraints != now.constraints) {
    return "constraints";
  }
  if (path != now.path) {
    return "path_changed";
  }
  if (now.worst + 0.0001f < worst) {
    return "wns_loss";
  }
  return "stable";
}

std::string describe(const Edit& edit, const tmap::Match_library& cells, bool sizes) {
  const auto& r = edit.request;
  std::ostringstream os;
  os << edit.transaction << ' ' << std::quoted(edit.module) << ' ' << std::quoted(edit.structure) << ' ' << r.variables << ' ' << r.truth << ' '
     << edit.companion << ' ' << edit.upstream << ' ' << edit.group << ' ' << edit.share << ' ' << edit.reordered;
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
    os << ' ' << std::quoted(inst.name);
    if (sizes) {
      os << ' ' << std::quoted(cells.gate(inst.gate).name);
    }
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
    os << ' ' << edit.binding.first << ' ' << edit.binding.flipped << ' ' << edit.binding.negated;
    if (edit.binding.inverters()) {
      os << ' ' << std::quoted(cells.gate(edit.inverter).name);
    }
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
  return os.str();
}

Cache::Cache(const Options& options, std::string_view top, const synth::Backsynth_seeds& seeds, const timing::fast::Report_inputs& inputs) {
  if (options.cache_directory.empty()) {
    return;
  }
  // A tie-disabled control must not replay a group recorded by the default search, including unary lanes.
  // Nor may a run with another critical band: its edits fail the other run's acceptance and the replay is lost.
  identity = std::format("bs7 {:016x} {:016x} {:016x} {:016x} {:016x} {:016x} tie={} price={} band={}/{}", kBsynSrcSalt, xag::kXagSrcSalt, tmap::kTmapSrcSalt,
                         fnv1a64(inputs.liberty_text), fnv1a64(seeds.recipe), fnv1a64(top), options.tie, options.price_copies,
                         options.strict ? 0.0 : options.critical_band, !options.strict && options.band_passing);
  if (options.match_window_percent > 0) {
    identity += std::format(" match={}", options.match_window_percent);
  }
  identity += std::format(" exponent={}", options.delay_exponent);
  if (options.mode == Mode::cells) {
    identity += std::format(" cells={}/{}/{}/{}/{} fanout={} virtual={}/{}", options.cell_inputs, options.cell_gates, options.rounds, options.cell_trade,
                            options.cell_batches, options.max_fanout, inputs.virtual_data_limits ? 1 + inputs.virtual_crossings : 0,
                            static_cast<unsigned>(inputs.virtual_order));
  }
  // Finished modules include physical clock trees. Their caps and eligible masters can change
  // without changing any logic in the mapped module or even the contents of the Liberty file.
  identity += std::format(" clocks={}/{}", options.fanout.clock_max, options.fanout.icg_fanout);
  for (const auto& master : inputs.wire.clock_buffers) {
    identity += std::format(" clock_buffer={:016x}", fnv1a64(master));
  }
  identity += inputs.model.key();
  if (options.clock_balance) {
    identity += " clock_balance";
  }
  if (options.clock_priority) {
    identity += " clock_priority";
  }
  if (options.arrival_credit) {
    identity += " arrival_credit";
    for (const auto& [name, floor] : options.lent) {
      identity += std::format(" lent={:016x}/{}/{}", fnv1a64(name), floor.setup_ps, floor.hold_ps);
    }
  }
  if (options.local_sizing) {
    identity += " local_sizing";
  }
  if (inputs.predict_gate_insertion) {
    identity += std::format(" predict_clock={}", inputs.clock_fanout);
  }
  file = fs::path(options.cache_directory) / std::format("{:016x}.edits", fnv1a64(identity));
}

void Cache::save(const tmap::Match_library& cells, std::span<const Edit> edits, const Replay_timing& published, Stats& stats) const {
  if (file.empty() || edits.empty()) {
    return;
  }
  std::ostringstream os;
  os << identity << '\n';
  // An edit without a canonical support cannot be found again. Leave it out, and with it the later ones that replay
  // finds bound to its cells: the search can redo them.
  const auto bindable = [](const Edit& edit) { return edit.support.size() == edit.request.variables && !edit.structure.empty(); };
  const auto kept = static_cast<size_t>(std::ranges::count_if(edits, bindable));
  if (!kept) {
    return;
  }
  os << std::format("{} {} {} {} {}\n", kept, published.constraints, published.coverage, published.path, published.worst);
  for (const auto& edit : edits) {
    if (!bindable(edit)) {
      diag::info("pass.tmap", "backward-cache-binding", "cache")
          .msg("not journaled, missing canonical support for {} transaction {}", edit.module, edit.transaction)
          .emit();
      continue;
    }
    os << describe(edit, cells) << '\n';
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
        stats.stored = static_cast<unsigned>(kept);
        return;
      }
    }
  }
  diag::warn("pass.tmap", "backward-cache-write", "io").msg("cannot write transaction cache {}", file.string()).emit();
}

std::vector<Edit> Cache::load(const tmap::Match_library& cells, const std::vector<tmap::Paired_cell>& pairs, Replay_timing& previous) const {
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
  size_t stored_count = 0;
  Replay_timing timing;
  if (!std::getline(is, row) || !(std::istringstream(row) >> stored_count >> timing.constraints >> timing.coverage >> timing.path >> timing.worst)
      || !std::isfinite(timing.worst)) {
    return {};
  }
  while (std::getline(is, row)) {
    std::istringstream line(row);
    Edit edit;
    auto& r = edit.request;
    if (!(line >> edit.transaction >> std::quoted(edit.module) >> std::quoted(edit.structure) >> r.variables >> r.truth >> edit.companion >> edit.upstream
          >> edit.group >> edit.share >> edit.reordered)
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
    r.available.resize(count(kMaxCone + tmap::kMaxGatePins));
    for (auto& value : r.available) {
      line >> value.truth;
    }
    edit.cone.resize(count(kMaxCone));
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
      line >> edit.binding.first >> edit.binding.flipped >> edit.binding.negated;
      if (edit.binding.inverters()) {
        std::string type;
        if (!(line >> std::quoted(type)) || !ids.contains(type)) {
          return {};
        }
        edit.inverter = ids.at(type);
      }
      edit.binding.inputs.resize(it->inputs.size());
      for (auto& pin : edit.binding.inputs) {
        line >> pin;
      }
    } else if (!verify(r, cells, edit.plan)) {
      return {};
    }
    // A record that ends in a number has already met the end of the row, where a peek would fail the stream.
    const auto more = [&] { return !line.eof() && line.peek() != std::char_traits<char>::eof(); };
    if (line && more() && line.peek() == ' ') {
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
    if (!line || edit.cone.empty() || r.available.size() < r.variables || more()) {
      return {};
    }
    result.push_back(std::move(edit));
  }
  // A master that disappeared may have removed a record during decoding.
  if (result.size() == stored_count) {
    previous = timing;
  }
  return result;
}

std::filesystem::path Cache::netlists() const {
  auto path = file;
  return file.empty() ? path : path.replace_extension(".netlists");
}
std::string Cache::key(const timing::fast::Report_inputs& inputs) const { return std::format("{} sdc={:016x}", identity, fnv1a64(inputs.sdc_text)); }

// The color slacks live beside the journal: every searching run rewrites them,
// while the journal keeps the edits of the last run that committed any.
void Cache::save_regions(const std::map<std::string, float, std::less<>>& regions) const {
  if (file.empty()) {
    return;
  }
  auto path = file;
  path.replace_extension(".regions");
  std::ostringstream os;
  os << identity << '\n';
  for (const auto& [name, slack] : regions) {
    os << std::quoted(name) << ' ' << std::format("{}", slack) << '\n';
  }
  const auto text = os.str();
  const auto tmp = path.string() + ".tmp";
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (!ec) {
    std::ofstream out(tmp);
    out << text << fnv1a64(text) << '\n';
    out.close();
    if (out) {
      fs::rename(tmp, path, ec);
      if (!ec) {
        return;
      }
    }
  }
  diag::warn("pass.tmap", "backward-cache-write", "io").msg("cannot write color slacks {}", path.string()).emit();
}

std::map<std::string, float, std::less<>> Cache::load_regions() const {
  if (file.empty()) {
    return {};
  }
  auto path = file;
  path.replace_extension(".regions");
  std::error_code ec;
  if (fs::file_size(path, ec) > (16u << 20) || ec) {
    return {};
  }
  std::ifstream stream(path);
  std::string bytes((std::istreambuf_iterator<char>(stream)), {});
  if (!bytes.starts_with(identity + "\n") || !bytes.ends_with('\n')) {
    return {};
  }
  const auto split = bytes.rfind('\n', bytes.size() - 2);
  if (split == std::string::npos || split < identity.size()
      || bytes.substr(split + 1) != std::to_string(fnv1a64(std::string_view(bytes).substr(0, split + 1))) + "\n") {
    return {};
  }
  std::map<std::string, float, std::less<>> result;
  std::istringstream is(bytes.substr(identity.size() + 1, split - identity.size()));
  std::string name;
  float slack = 0;
  while (is >> std::quoted(name) >> slack) {
    if (!std::isfinite(slack)) {
      return {};
    }
    result.emplace(std::move(name), slack);
  }
  return is.eof() ? result : std::map<std::string, float, std::less<>>{};
}

}  // namespace livehd::bsyn
