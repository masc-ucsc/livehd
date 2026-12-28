// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "lhd_compile_cache.hpp"

#include <unistd.h>

#if defined(__APPLE__)
#include <sys/clonefile.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "attrs.hpp"
#include "compile_salt.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "eprp.hpp"
#include "file_utils.hpp"
#include "graph_library_singleton.hpp"
#include "lhd_kernel_internal.hpp"
#include "lnast.hpp"
#include "node_util.hpp"
#include "prp2lnast.hpp"
#include "prp_import.hpp"
#include "prp_type_alias.hpp"
#include "pyrope_migration.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "semdiff.hpp"
#include "sim_artifact_salt.hpp"
#include "sim_events.hpp"
#include "upass_runner.hpp"
#include "upass_tolg.hpp"
#include "woothash.hpp"
#include "worker_pool.hpp"  // livehd::run_workers (big-stack workers)

namespace lhd {

namespace fs = std::filesystem;

namespace {

struct Source_unit {
  std::string name;
  std::string path;      // user-tree path used in SourceIds
  std::string abs_path;  // read-only resolver identity
  std::string bytes;     // the hermetic per-run snapshot
  std::vector<std::string> imports;
  std::map<std::string, std::string> import_bindings;
  uint64_t semantic_hash{0};
  uint64_t interface_hash{0};
  bool exact_snapshot_match{false};
  bool reuse_parse{false};
  bool snapshot_unavailable{false};
  bool exact_prior_match{false};
  bool exact_interface_match{false};
  std::string snapshot_file;
  std::shared_ptr<Lnast> lnast;
};

struct Prior_unit {
  uint64_t snapshot_bytes{0};
  uint64_t semantic_hash{0};
  uint64_t interface_hash{0};
  std::string snapshot_file;
  std::string path;
  std::vector<std::string> imports;
  std::map<std::string, std::string> import_bindings;
};

struct Prior_cache {
  bool compatible{false};
  std::map<std::string, Prior_unit> units;
  std::map<std::string, std::shared_ptr<Lnast>> lnasts;
};

struct Graph_row {
  std::string name;
  std::string owner;
  std::string unit_key;
  uint64_t interface_hash{0};
  bool has_body{false};
  bool snapshot_local{false};
  uint64_t h0{0};
  uint64_t h1{0};
  std::vector<std::string> inlined;
  // A module the storing compile held (var.graphs), not merely one a shared
  // library also holds: only these are this design's to restore. Set by the
  // store and carried by the inventory; graph_rows cannot derive it.
  bool design{false};
};

struct Artifact_file {
  std::string path;
  uint64_t size{0};
  int64_t mtime{0};
};

// A diagnostic the GRAPH PIPELINE produced, carried with the generation so a
// warm restore can reproduce it. A total restore skips upass, tolg, cprop and
// pass.formal outright, so without replay a warm compile prints strictly fewer
// records than the cold compile of the same sources — measured on minion: 44
// cold against 24 warm. `pass.formal` warnings used to be handled by refusing
// to store the generation at all, which cost such a design every byte of graph
// reuse forever.
//
// The carried type is `livehd::diag::Diagnostic` itself, never a hand-picked
// subset: replay is a plain `sink().emit()`, so a field added to the record
// (the structured verdict/engine/attrs payload was already there) can never be
// silently dropped on the warm path. Every non-error severity rides — an `info`
// progress record from a pipeline pass (pass.bitfuzz) is skipped by a warm
// restore exactly like a warning, and errors cannot reach here at all (the
// store bails on has_errors()).

// `String(data, size)`, never `String(c_str())`: an embedded NUL would silently
// truncate the value, and every call would pay a strlen.
template <typename W>
void write_json_string(W& w, const char* key, std::string_view v) {
  w.Key(key);
  w.String(v.data(), static_cast<rapidjson::SizeType>(v.size()));
}

// The span is carried VERBATIM from the generation that produced it. After a
// comment-only edit the byte offsets of the edited file have shifted, so a
// replayed location can be stale by exactly that insertion — the srcmap
// exemption the warm==cold rule already grants (H5). Re-resolving it would need
// the post-parse trees the restore exists to avoid building.
//
// Field-for-field the same shape core/diag.cpp `append_span` writes into the
// JSONL stream, `file_id` included: a span that carries only a producer-local
// file id is NOT null, so dropping the member would flip is_null() and lose the
// location outright on the way back.
template <typename W>
void write_span(W& w, const livehd::diag::Span& span) {
  if (span.is_null()) {
    w.Null();
    return;
  }
  w.StartObject();
  const auto u64 = [&](const char* k, const std::optional<uint64_t>& v) {
    if (v) {
      w.Key(k);
      w.Uint64(*v);
    }
  };
  const auto u32 = [&](const char* k, const std::optional<uint32_t>& v) {
    if (v) {
      w.Key(k);
      w.Uint(*v);
    }
  };
  u64("source_id", span.source_id);
  u32("file_id", span.file_id);
  if (!span.file.empty()) {
    write_json_string(w, "file", span.file);
  }
  u64("start_byte", span.start_byte);
  u64("end_byte", span.end_byte);
  u32("start_line", span.start_line);
  u32("start_col", span.start_col);
  u32("end_line", span.end_line);
  u32("end_col", span.end_col);
  w.EndObject();
}

std::optional<livehd::diag::Span> read_span(const rapidjson::Value& v) {
  livehd::diag::Span span;
  if (v.IsNull()) {
    return span;
  }
  if (!v.IsObject()) {
    return std::nullopt;
  }
  if (v.HasMember("file") && v["file"].IsString()) {
    span.file = v["file"].GetString();
  }
  const auto u64 = [&](const char* k, std::optional<uint64_t>& dst) {
    if (v.HasMember(k) && v[k].IsUint64()) {
      dst = v[k].GetUint64();
    }
  };
  const auto u32 = [&](const char* k, std::optional<uint32_t>& dst) {
    if (v.HasMember(k) && v[k].IsUint()) {
      dst = v[k].GetUint();
    }
  };
  u64("source_id", span.source_id);
  u32("file_id", span.file_id);
  u64("start_byte", span.start_byte);
  u64("end_byte", span.end_byte);
  u32("start_line", span.start_line);
  u32("start_col", span.start_col);
  u32("end_line", span.end_line);
  u32("end_col", span.end_col);
  return span;
}

// Severity travels by NAME, not by the enum's underlying value: the code salt
// covers the front end and lowering, not core/diag.hpp, so a reordered enum
// would otherwise reinterpret every stored record instead of refusing it.
std::optional<livehd::diag::Severity> severity_from(std::string_view name) {
  using livehd::diag::Severity;
  for (const auto sev : {Severity::error, Severity::warning, Severity::note, Severity::info}) {
    if (livehd::diag::to_string(sev) == name) {
      return sev;
    }
  }
  return std::nullopt;
}

template <typename W>
void write_diag(W& w, const livehd::diag::Diagnostic& d) {
  w.StartObject();
  write_json_string(w, "severity", livehd::diag::to_string(d.severity));
  write_json_string(w, "pass", d.pass);
  write_json_string(w, "code", d.code);
  write_json_string(w, "category", d.category);
  write_json_string(w, "message", d.message);
  write_json_string(w, "hint", d.hint);
  w.Key("span");
  write_span(w, d.span);
  w.Key("see");
  w.StartArray();
  for (const auto& text : d.see) {
    w.String(text.data(), static_cast<rapidjson::SizeType>(text.size()));
  }
  w.EndArray();
  w.Key("notes");
  w.StartArray();
  for (const auto& note : d.notes) {
    w.StartObject();
    write_json_string(w, "message", note.message);
    w.Key("span");
    write_span(w, note.span);
    w.EndObject();
  }
  w.EndArray();
  w.Key("deferred");
  w.Bool(d.deferred);
  write_json_string(w, "verdict", d.verdict);
  write_json_string(w, "engine", d.engine);
  w.Key("duration_ms");
  w.Int64(d.duration_ms);
  w.Key("attrs");
  w.StartArray();
  for (const auto& [key, value] : d.attrs) {
    w.StartObject();
    write_json_string(w, "key", key);
    write_json_string(w, "value", value);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
}

std::optional<livehd::diag::Diagnostic> read_diag(const rapidjson::Value& v) {
  const auto str = [&](const char* k) { return v.HasMember(k) && v[k].IsString(); };
  if (!v.IsObject() || !str("severity") || !str("pass") || !str("code") || !str("category") || !str("message") || !str("hint") || !v.HasMember("span")
      || !v.HasMember("see") || !v["see"].IsArray() || !v.HasMember("notes") || !v["notes"].IsArray() || !v.HasMember("deferred") || !v["deferred"].IsBool()
      || !str("verdict") || !str("engine") || !v.HasMember("duration_ms") || !v["duration_ms"].IsInt64() || !v.HasMember("attrs") || !v["attrs"].IsArray()) {
    return std::nullopt;
  }
  livehd::diag::Diagnostic d;
  const auto sev = severity_from(v["severity"].GetString());
  if (!sev) {
    return std::nullopt;
  }
  d.severity = *sev;
  d.pass = v["pass"].GetString();
  d.code = v["code"].GetString();
  d.category = v["category"].GetString();
  // Sink::emit debug-asserts the pinned category vocabulary, so a damaged
  // generation must be REFUSED here rather than abort the process on replay.
  if (!livehd::diag::is_known_category(d.category)) {
    return std::nullopt;
  }
  d.message = v["message"].GetString();
  d.hint = v["hint"].GetString();
  auto span = read_span(v["span"]);
  if (!span) {
    return std::nullopt;
  }
  d.span = std::move(*span);
  for (const auto& see_ref : v["see"].GetArray()) {
    if (!see_ref.IsString()) {
      return std::nullopt;
    }
    d.see.emplace_back(see_ref.GetString());
  }
  for (const auto& note : v["notes"].GetArray()) {
    if (!note.IsObject() || !note.HasMember("message") || !note["message"].IsString() || !note.HasMember("span")) {
      return std::nullopt;
    }
    auto note_span = read_span(note["span"]);
    if (!note_span) {
      return std::nullopt;
    }
    d.notes.push_back(livehd::diag::Note{note["message"].GetString(), std::move(*note_span)});
  }
  d.deferred = v["deferred"].GetBool();
  d.verdict = v["verdict"].GetString();
  d.engine = v["engine"].GetString();
  d.duration_ms = v["duration_ms"].GetInt64();
  for (const auto& attr : v["attrs"].GetArray()) {
    if (!attr.IsObject() || !attr.HasMember("key") || !attr["key"].IsString() || !attr.HasMember("value") || !attr["value"].IsString()) {
      return std::nullopt;
    }
    d.attrs.emplace_back(attr["key"].GetString(), attr["value"].GetString());
  }
  return d;
}

struct Stored_diag {
  std::string owner;
  livehd::diag::Diagnostic diagnostic;
};

// A runner-minted tree of the stored forest (a generic specialization or a
// lifted loop body; its graph shares its name): its lnast_order position and
// the trees whose call sites minted it (Lnast::get_minters).
struct Stored_mint {
  size_t index{0};
  std::vector<std::string> minters;
};

// A source unit of the stored generation's closure: its body key (unit_key)
// and its source interface hash, as they were when the generation was stored.
struct Stored_unit {
  std::string key;
  uint64_t interface_hash{0};
};

struct Graph_inventory {
  std::string closure_key;
  bool whole_design_only{false};
  std::map<std::string, Stored_unit> units;
  std::vector<std::string> lnast_order;
  std::optional<std::vector<size_t>> test_units;
  std::vector<Stored_mint> mints;
  std::vector<Graph_row> rows;
  std::vector<Artifact_file> artifact_files;
  std::vector<Stored_diag> pipeline_diags;
};

// Re-emit a generation's stored pipeline records. Only legal when the restore
// is TOTAL: the pipeline then ran over no graph in this process, so the
// replayed set is exactly what a cold run would have printed.
void replay_pipeline_diags(const Graph_inventory& inventory, const std::set<std::string>* clean = nullptr) {
  for (const auto& stored : inventory.pipeline_diags) {
    if (clean != nullptr && (stored.owner.empty() || !clean->contains(stored.owner))) {
      continue;
    }
    livehd::diag::sink().emit(stored.diagnostic);
  }
}

std::string lnast_unit_dir(std::string_view snapshot_file);
std::shared_ptr<Lnast> load_compact_lnast(const std::string& dir, std::string_view expected_name, std::optional<uint64_t> expected_hash = {});

uint64_t hash_bytes(std::string_view text) { return lh::woothash64(text.data(), text.size(), 1021); }

std::string slurp(const std::string& path) {
  if (const auto text = livehd::prp_library::source(path)) {
    return std::string(*text);
  }
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    throw Lhd_error{"missing_file", std::format("could not read Pyrope source {}", path), "check the import path and file permissions"};
  }
  ifs.seekg(0, std::ios::end);
  const auto end = ifs.tellg();
  if (end < 0) {
    throw Lhd_error{"missing_file", std::format("failed while reading Pyrope source {}", path), ""};
  }
  std::string text(static_cast<size_t>(end), '\0');
  ifs.seekg(0, std::ios::beg);
  if (!text.empty()) {
    ifs.read(text.data(), static_cast<std::streamsize>(text.size()));
  }
  if (!ifs) {
    throw Lhd_error{"missing_file", std::format("failed while reading Pyrope source {}", path), ""};
  }
  return text;
}

std::optional<std::string> try_slurp(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::nullopt;
  }
  ifs.seekg(0, std::ios::end);
  const auto end = ifs.tellg();
  if (end < 0) {
    return std::nullopt;
  }
  std::string text(static_cast<size_t>(end), '\0');
  ifs.seekg(0, std::ios::beg);
  if (!text.empty()) {
    ifs.read(text.data(), static_cast<std::streamsize>(text.size()));
  }
  if (!ifs) {
    return std::nullopt;
  }
  return text;
}

enum class File_compare { equal, appended_comments, different, unavailable };

// A successfully parsed file ending at a line boundary can only gain
// whitespace or line comments here. Leave all other edits to the parser.
bool only_comment_lines(std::string_view suffix) {
  while (!suffix.empty()) {
    const auto end = suffix.find('\n');
    auto line = suffix.substr(0, end);
    const auto first = line.find_first_not_of(" \t");
    if (first != std::string_view::npos && !line.substr(first).starts_with("//")) {
      return false;
    }
    if (line.find_first_of("\r\0", 0, 2) != std::string_view::npos) {
      return false;
    }
    if (end == std::string_view::npos) {
      break;
    }
    suffix.remove_prefix(end + 1);
  }
  return true;
}

File_compare compare_file_bytes(const std::string& path, std::string_view bytes, uint64_t snapshot_bytes) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return File_compare::unavailable;
  }
  ifs.seekg(0, std::ios::end);
  const auto end = ifs.tellg();
  if (end < 0) {
    return File_compare::unavailable;
  }
  const auto size = static_cast<uint64_t>(end);
  if (size != snapshot_bytes) {
    return File_compare::unavailable;  // A truncated snapshot cannot authorize prefix reuse.
  }
  auto result = File_compare::equal;
  if (size != bytes.size()) {
    if (size == 0 || size > bytes.size() || bytes[size - 1] != '\n' || !only_comment_lines(bytes.substr(size))) {
      return File_compare::different;
    }
    result = File_compare::appended_comments;
    bytes = bytes.substr(0, size);
  }
  ifs.seekg(0, std::ios::beg);
  std::array<char, 64 * 1024> chunk;
  size_t offset = 0;
  while (offset < bytes.size()) {
    const auto count = std::min(chunk.size(), bytes.size() - offset);
    ifs.read(chunk.data(), static_cast<std::streamsize>(count));
    if (!ifs) {
      return File_compare::unavailable;
    }
    if (!std::equal(chunk.data(), chunk.data() + count, bytes.data() + offset)) {
      return File_compare::different;
    }
    offset += count;
  }
  return result;
}

std::string normalized_user_path(std::string_view p) { return fs::path(p).lexically_normal().string(); }

using Dependents = std::map<std::string, std::set<std::string>>;

std::vector<Source_unit> capture_closure(const std::vector<std::string>& seeds, const Eprp_var& var, const Prior_cache* prior, const std::string& scope,
                                         Dependents& importers, std::vector<Pyrope_edge>* edges = nullptr) {
  if (seeds.empty()) {
    return {};
  }
  // A unit's public key is its source path relative to the common seed directory.
  // Resolving the physical file first also unifies aliases such as lib/../lib/x.
  fs::path root = fs::path(livehd::prp_import::abspath_of(seeds.front())).parent_path();
  for (const auto& seed : seeds) {
    const fs::path dir = fs::path(livehd::prp_import::abspath_of(seed)).parent_path();
    while (true) {
      const auto rel = dir.lexically_relative(root);
      if (rel.empty() || rel.begin()->string() != "..") {
        break;
      }
      const auto parent = root.parent_path();
      if (parent == root) {
        break;
      }
      root = parent;
    }
  }
  const auto name_of = [&](const std::string& path) {
    if (livehd::prp_library::is_library_path(path)) {
      return livehd::prp_library::unit_of(path);
    }
    return fs::path(livehd::prp_import::abspath_of(path)).lexically_relative(root).replace_extension().generic_string();
  };

  // Seeds in CLI order, then one sorted breadth of local imports at a time.
  std::vector<std::string> pending;
  std::set<std::string> scheduled;
  // The one source of each unit name. Only a library module and a file of the
  // design (`./prp/cursor.prp`) can claim the same one.
  std::map<std::string, std::string> source_of;
  const auto claim_unit = [&](const std::string& unit, const std::string& path) {
    const auto abs = livehd::prp_import::abspath_of(path);
    const auto it = source_of.emplace(unit, abs).first;
    if (it->second != abs) {
      const auto& file = livehd::prp_library::is_library_path(abs) ? it->second : abs;
      throw Lhd_error{"config", std::format("the design uses both the library module `{}` and its own unit of that name, {}", unit, file),
                      "`prp` names the library inside lhd; rename that directory of the design"};
    }
  };
  std::map<std::string, std::set<std::string>> seed_by_stem;
  for (const auto& path : seeds) {
    const auto name = name_of(path);
    seed_by_stem[livehd::prp_import::unit_name_of(path)].insert(name);
    claim_unit(name, path);
    if (scheduled.insert(name).second) {
      pending.push_back(normalized_user_path(path));
    }
  }
  std::set<std::string> preloaded;
  for (const auto& ln : var.lnasts) {
    preloaded.emplace(ln->get_top_module_name());
  }
  livehd::prp_import::Resolver resolver;
  std::vector<Source_unit> out;
  std::set<std::string> had_templates;  // units whose PRIOR snapshot declared type templates
  std::set<std::string> had_combs;      // units whose PRIOR snapshot declared a comb (importer conversion)
  while (!pending.empty()) {
    std::map<std::string, std::string> next;
    for (const auto& path : pending) {
      const auto name = name_of(path);
      const auto abs = livehd::prp_import::abspath_of(path);
      Source_unit unit;
      unit.name = name;
      unit.path = normalized_user_path(path);
      unit.abs_path = abs;
      unit.bytes = slurp(path);
      if (prior != nullptr) {
        const auto old = prior->units.find(unit.name);
        if (old != prior->units.end() && old->second.path == unit.path) {
          const auto comparison = compare_file_bytes(scope + "/pyrope/" + old->second.snapshot_file, unit.bytes, old->second.snapshot_bytes);
          if (comparison == File_compare::equal || comparison == File_compare::appended_comments) {
            unit.exact_snapshot_match = comparison == File_compare::equal;
            unit.reuse_parse = true;
            unit.imports = old->second.imports;
          } else {
            if (comparison == File_compare::unavailable) {
              unit.snapshot_unavailable = true;
            }
            // An edit that deletes or renames the last template leaves bytes that
            // no longer look templated, yet importers expanded the old text.
            std::error_code old_ec;
            const auto old_snapshot = scope + "/pyrope/" + old->second.snapshot_file;
            if (fs::is_regular_file(old_snapshot, old_ec) && !old_ec) {
              const auto old_bytes = slurp(old_snapshot);
              if (prp_type_alias::might_have_templates(old_bytes)) {
                had_templates.insert(unit.name);
              }
              if (old_bytes.find("comb") != std::string::npos) {
                had_combs.insert(unit.name);
              }
            }
          }
        }
      }
      if (!unit.reuse_parse) {
        try {
          unit.imports = Prp2lnast::scan_imports(unit.path, unit.bytes);
        } catch (...) {
          if (edges) {
            throw;
          }
          // The full parser below owns syntax diagnostics. An unterminated token
          // means this compile will fail before any missing import can matter.
          unit.imports.clear();
        }
      }
      for (const auto& raw : unit.imports) {
        if (edges) {
          edges->push_back({name, raw, {}});
        }
        if (raw.starts_with("lg:") || raw.starts_with("ln:")) {
          continue;
        }
        const auto candidates = livehd::prp_import::candidates(raw);
        const auto bind = [&](const std::string& candidate, const std::string& target) {
          if (candidate != target) {
            unit.import_bindings.emplace(raw, target + raw.substr(candidate.size()));
          }
          if (edges) {
            edges->back().target = target;
          }
          importers[target].insert(name);
        };
        bool local = false;
        for (const auto& candidate : candidates) {
          // The parse warns about a local file the library name hides.
          if (livehd::prp_library::is_reserved(candidate) && !resolver.find_file(livehd::prp_import::dir_of(path), candidate).empty()) {
            unit.reuse_parse = false;
          }
          const auto resolved = resolver.find(livehd::prp_import::dir_of(path), candidate);
          if (resolved.empty()) {
            continue;
          }
          const auto target = name_of(resolved);
          bind(candidate, target);
          claim_unit(target, resolved);
          if (!preloaded.contains(target) && scheduled.insert(target).second) {
            next.emplace(target, normalized_user_path(resolved));
          }
          local = true;
          break;
        }
        if (!local) {
          // A source can also import a separately supplied unit, without a
          // sibling file. Preserve that spelling when there is one provider.
          for (const auto& candidate : candidates) {
            if (preloaded.contains(candidate)) {
              break;
            }
            if (auto it = seed_by_stem.find(candidate); it != seed_by_stem.end()) {
              if (it->second.size() != 1) {
                throw Lhd_error{"config", std::format("ambiguous import '{}' in {}", raw, path), "use a package-relative import"};
              }
              bind(candidate, *it->second.begin());
              break;
            }
          }
        }
      }
      if (unit.reuse_parse && prior->units.at(name).import_bindings != unit.import_bindings) {
        unit.reuse_parse = false;
      }
      out.push_back(std::move(unit));
    }
    pending.clear();
    for (auto& [name, path] : next) {
      pending.push_back(std::move(path));
    }
  }
  // A parameterized type alias is expanded in the IMPORTER, from the exporter's
  // source text (prp_type_alias.hpp), so an importer's cached LNAST is stale
  // whenever such an exporter changed, directly or through another importer
  // that re-exports its aliases: lower every dependent again.
  {
    std::map<std::string, Source_unit*> by_name;
    for (auto& unit : out) {
      by_name.emplace(unit.name, &unit);
    }
    std::set<std::string> dirty;
    std::vector<std::string> work;
    for (const auto& unit : out) {
      if (!unit.reuse_parse && (had_templates.contains(unit.name) || prp_type_alias::might_have_templates(unit.bytes)) && dirty.insert(unit.name).second) {
        work.push_back(unit.name);
      }
    }
    while (!work.empty()) {
      const auto cur = std::move(work.back());
      work.pop_back();
      const auto it = importers.find(cur);
      if (it == importers.end()) {
        continue;
      }
      for (const auto& importer : it->second) {
        if (const auto u = by_name.find(importer); u != by_name.end()) {
          u->second->reuse_parse = false;
        }
        if (dirty.insert(importer).second) {
          work.push_back(importer);
        }
      }
    }
  }
  // `fluid p = f(…)` with an imported comb f becomes `fluid stage[1] p = f(…)` in
  // the IMPORTER, from the exporter's source (Prp2lnast::is_imported_comb): an
  // importer that uses `fluid` is stale when an exporter that declares (or
  // declared) a comb changed, since f may have become or stopped being a comb.
  {
    std::map<std::string, Source_unit*> by_name;
    for (auto& unit : out) {
      by_name.emplace(unit.name, &unit);
    }
    for (const auto& unit : out) {
      if (unit.reuse_parse || (!had_combs.contains(unit.name) && unit.bytes.find("comb") == std::string::npos)) {
        continue;
      }
      const auto it = importers.find(unit.name);
      if (it == importers.end()) {
        continue;
      }
      for (const auto& importer : it->second) {
        if (const auto u = by_name.find(importer); u != by_name.end() && u->second->bytes.find("fluid") != std::string::npos) {
          u->second->reuse_parse = false;
        }
      }
    }
  }
  // Keep snapshot numbering independent of visitation order.
  std::map<std::string, Source_unit*> sorted;
  for (auto& unit : out) {
    sorted.emplace(unit.name, &unit);
  }
  size_t ordinal = 0;
  for (auto& [name, unit] : sorted) {
    unit->snapshot_file = std::format("unit_{:08}.prp", ordinal++);
  }
  return out;
}

void digest_node(const Lnast& ln, const Lnast_nid& nid, std::string& bytes) {
  const auto type = static_cast<uint16_t>(ln.get_type(nid));
  bytes.append(reinterpret_cast<const char*>(&type), sizeof(type));
  const auto name = ln.get_name(nid);
  const auto size = static_cast<uint64_t>(name.size());
  bytes.append(reinterpret_cast<const char*>(&size), sizeof(size));
  bytes.append(name);
  bytes.push_back('(');
  for (const auto& child : ln.children(nid)) {
    digest_node(ln, child, bytes);
  }
  bytes.push_back(')');
}

uint64_t semantic_hash(const Lnast& ln) {
  std::string bytes;
  digest_node(ln, ln.get_root(), bytes);
  bytes += ln.get_simulation_init();
  return hash_bytes(bytes);
}

bool semantic_identical_node(const Lnast& a, const Lnast_nid& an, const Lnast& b, const Lnast_nid& bn) {
  if (a.get_type(an) != b.get_type(bn) || a.get_name(an) != b.get_name(bn)) {
    return false;
  }
  auto ac = a.children(an);
  auto bc = b.children(bn);
  auto ai = ac.begin();
  auto bi = bc.begin();
  while (ai != ac.end() && bi != bc.end()) {
    if (!semantic_identical_node(a, *ai, b, *bi)) {
      return false;
    }
    ++ai;
    ++bi;
  }
  return ai == ac.end() && bi == bc.end();
}

bool semantic_identical(const Lnast& a, const Lnast& b) {
  return a.get_simulation_init() == b.get_simulation_init() && semantic_identical_node(a, a.get_root(), b, b.get_root());
}

// The interface digest is currently the FULL semantic digest, func_def bodies
// included. An earlier draft masked func_def stmts as "<body>" so a body-only
// edit would not count as an interface change — but a func_def body kept in a
// source wrapper (a hoisted tuple method, or any non-streamed lambda) IS
// observable across the module boundary: the shared runner registry UFCS-
// inlines and comptime-folds it into importers' graphs, and nothing records
// that dependency (attrs::legalize_inlined only covers legalize's false-loop
// dissolution). Masking those bodies let an importer's stale cached graph
// restore after a body-only edit of the exporter (reproduced: an imported
// `pub const Obj = (…, comb bump(self,…))` UFCS-called from another unit kept
// the old body on a warm compile — a silent miscompile). Until LNAST-level
// body consumption is tracked per caller, the interface digest must stay
// body-sensitive; streamed lambdas already are through their marker
// fingerprint.
uint64_t source_interface_hash(const Lnast& ln) { return semantic_hash(ln); }

bool interface_identical(const Lnast& a, const Lnast& b) { return semantic_identical(a, b); }

// A `clear` input is minted on a callee only
// where a clear binder reaches it, so a mod's interface depends on its CALLERS
// (the flood runs downward, unlike the minted clock/reset). A caller-side edit
// that adds, removes or re-routes a binder must therefore re-lower the callees
// below it even though their own sources are unchanged. This is the part of a
// unit that can move that flood: every call (callee spelling, whether it binds
// `clear=` by name) and every `Clear` type use, over the unit and its streamed
// lambdas, as a sorted list. Conservative: any call-list change counts.
// The activation flood (`__valid`, the per-stage valid taps of a pipe) runs
// downward the same way from a call under a runtime `if`/`match` arm
// (upass_tolg collect_guarded_callee_names), so each call also records whether
// it sits in such an arm: an unconditional call made conditional re-lowers
// the callee too. So does a call that a fluid stage starts to make: its commit
// says when the callee asserts.
void clear_flood_shape_walk(const Lnast& ln, const Lnast_nid& nid, std::vector<std::string>& out, bool guarded, bool at_commit) {
  const auto type = ln.get_type(nid);
  if (Lnast_ntype::is_prim_type_clear(type)) {
    out.emplace_back("Clear");
  }
  if (Lnast_ntype::is_func_call(type)) {
    const auto c0 = ln.get_first_child(nid);
    const auto c1 = c0.is_invalid() ? c0 : ln.get_sibling_next(c0);
    if (!c1.is_invalid()) {
      bool binds = false;
      for (auto a = ln.get_sibling_next(c1); !a.is_invalid(); a = ln.get_sibling_next(a)) {
        if (Lnast_ntype::is_store(ln.get_type(a))) {
          if (const auto key = ln.get_first_child(a); !key.is_invalid() && ln.get_name(key) == "clear") {
            binds = true;
          }
        }
      }
      out.emplace_back(std::format("call:{}:{}:{}", ln.get_name(c1), binds ? 1 : 0, (guarded ? 1 : 0) + (at_commit ? 2 : 0)));
    }
  }
  // Child 0 of an if is the first condition (the surrounding context); every
  // later child is an arm or a later condition, hence conditionally reached.
  const bool branches = Lnast_ntype::is_if(type) || Lnast_ntype::is_unique_if(type);
  size_t ordinal = 0;
  for (const auto& c : ln.children(nid)) {
    clear_flood_shape_walk(ln, c, out, guarded || (branches && ordinal != 0), at_commit);
    at_commit = at_commit || ln.is_commit_marker(c);
    ++ordinal;
  }
}

std::vector<std::string> clear_flood_shape(const Lnast& ln) {
  std::vector<std::string> out;
  clear_flood_shape_walk(ln, ln.get_root(), out, false, false);
  for (const auto& streamed : ln.streamed_lambdas()) {
    if (streamed) {
      clear_flood_shape_walk(*streamed, streamed->get_root(), out, false, false);
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::string closure_key(const std::vector<Source_unit>& units) {
  std::string bytes;
  for (const auto& unit : units) {
    bytes += unit.name;
    bytes.push_back('\0');
    bytes += std::format("{:016x}", unit.semantic_hash);
    bytes.push_back('\0');
    for (const auto& import : unit.imports) {
      bytes += import;
      bytes.push_back('\0');
    }
    bytes.push_back('\xff');
  }
  return std::format("{:016x}", hash_bytes(bytes));
}

std::map<std::string, std::string> unit_body_keys(const std::vector<Source_unit>& units) {
  std::map<std::string, std::string> keys;
  for (const auto& unit : units) {
    keys.emplace(unit.name, std::format("{:016x}", unit.semantic_hash));
  }
  return keys;
}

// Whether a unit still matches a reference closure (the prior manifest, or
// the stored graph generation): its body and its source interface. A unit
// absent from the reference matches neither.
struct Unit_match {
  bool body{false};
  bool interface{false};
};

// An interface edit crosses the scanner's reverse import edges. A body-only
// edit crosses the edges legalize actually inlined.
std::vector<std::string> clean_units(const std::vector<Source_unit>& units, const std::map<std::string, Unit_match>& match, size_t reference_units,
                                     const Dependents& imports, const Dependents& inlined, const std::set<std::string>& clear_roots = {}) {
  if (reference_units != units.size() || match.size() != units.size()) {
    // The current edges cannot describe an exporter that left the closure.
    return {};
  }
  auto propagate = [](std::set<std::string>& affected, const Dependents& callers) {
    std::vector<std::string> queue(affected.begin(), affected.end());
    for (size_t i = 0; i < queue.size(); ++i) {
      const auto it = callers.find(queue[i]);
      if (it != callers.end()) {
        for (const auto& caller : it->second) {
          if (affected.insert(caller).second) {
            queue.push_back(caller);
          }
        }
      }
    }
  };
  std::set<std::string> dirty;
  for (const auto& [name, m] : match) {
    if (!m.interface) {
      dirty.insert(name);
    }
  }
  propagate(dirty, imports);
  for (const auto& [name, m] : match) {
    if (!m.body) {
      dirty.insert(name);
    }
  }
  propagate(dirty, inlined);
  // A unit whose clear-flood shape changed dirties everything it
  // (transitively) imports: their minted `clear` inputs may appear or vanish.
  if (!clear_roots.empty()) {
    Dependents imported;  // importer -> the units it imports
    for (const auto& [callee, callers] : imports) {
      for (const auto& caller : callers) {
        imported[caller].insert(callee);
      }
    }
    std::set<std::string> down(clear_roots.begin(), clear_roots.end());
    propagate(down, imported);
    // Their interfaces may move, so every other importer of them re-binds too
    // (a restored instance would keep the old port list).
    std::set<std::string> up(down.begin(), down.end());
    propagate(up, imports);
    dirty.insert(up.begin(), up.end());
  }
  std::vector<std::string> clean;
  for (const auto& unit : units) {
    if (!dirty.contains(unit.name)) {
      clean.push_back(unit.name);
    }
  }
  return clean;
}

// compile_cache_unit_keys retains the sorted order of unit_body_keys.
// Avoid scanning the entire source closure for every graph in the cache.
auto find_unit(std::string_view name, const Result& res) {
  const auto& keys = res.compile_cache_unit_keys;
  const auto it = std::lower_bound(keys.begin(), keys.end(), name, [](const auto& row, std::string_view key) { return row.first < key; });
  return it != keys.end() && it->first == name ? it : keys.end();
}

std::string owner_of(std::string_view artifact, const Result& res) {
  // Try the exact name and then the longest dotted prefix with a nonempty suffix.
  if (const auto it = find_unit(artifact, res); it != res.compile_cache_unit_keys.end()) {
    return it->first;
  }
  auto prefix = artifact;
  while (!prefix.empty()) {
    const auto dot = prefix.rfind('.');
    if (dot == std::string_view::npos) {
      break;
    }
    prefix = prefix.substr(0, dot);
    if (dot + 1 < artifact.size()) {
      if (const auto it = find_unit(prefix, res); it != res.compile_cache_unit_keys.end()) {
        return it->first;
      }
    }
  }
  return {};
}

std::string key_of(std::string_view owner, const Result& res) {
  if (const auto it = find_unit(owner, res); it != res.compile_cache_unit_keys.end()) {
    return it->second;
  }
  return {};
}

std::string diagnostic_owner(const livehd::diag::Diagnostic& diagnostic, const Prior_cache& current, const Result& res) {
  const auto owner_from_file = [&](std::string_view raw) {
    if (raw.empty()) {
      return std::string{};
    }
    const auto file = fs::path(raw).lexically_normal();
    std::string exact;
    std::string basename;
    bool basename_ambiguous = false;
    for (const auto& [name, unit] : current.units) {
      const auto candidate = fs::path(unit.path).lexically_normal();
      if (candidate == file) {
        exact = name;
        break;
      }
      if (candidate.filename() == file.filename()) {
        if (!basename.empty() && basename != name) {
          basename_ambiguous = true;
        }
        basename = name;
      }
    }
    return !exact.empty() ? exact : (!basename_ambiguous ? basename : std::string{});
  };
  if (auto owner = owner_from_file(diagnostic.span.file); !owner.empty()) {
    return owner;
  }
  for (const auto& note : diagnostic.notes) {
    if (auto owner = owner_from_file(note.span.file); !owner.empty()) {
      return owner;
    }
  }
  // A graph-oriented diagnostic may have no source span but carry its def in a
  // structured attribute. Only accept an exact graph-name ownership match;
  // free-form messages are never parsed into cache authority.
  for (const auto& [key, value] : diagnostic.attrs) {
    if (key == "graph" || key == "module" || key == "def" || key == "top") {
      if (auto owner = owner_of(value, res); !owner.empty()) {
        return owner;
      }
    }
  }
  return {};
}

std::string scope_name(const Options& opts, const std::vector<std::string>& seeds) {
  std::string raw = opts.top.empty() ? livehd::prp_import::unit_name_of(seeds.front()) : opts.top;
  std::string out;
  out.reserve(raw.size());
  for (const unsigned char c : raw) {
    out += std::isalnum(c) || c == '.' || c == '_' || c == '-' ? static_cast<char>(c) : '_';
  }
  if (out != raw) {
    out += std::format("_{:08x}", static_cast<uint32_t>(hash_bytes(raw)));
  }
  return out.empty() ? "default" : out;
}

std::string context_descriptor(const Options& opts) {
  std::string text
      = std::format("top={}|pipeline=cprop[{}],bitwidth|formal_preflight={}", opts.top, cprop_engine_descriptor(opts), opts.compile_formal_preflight);
  // Keep opt-in optimized graphs separate from unoptimized source compiles.
  text += std::format("|satopt={}", satopt_during_compile(opts));
  // lhd sim --set sim.fluid.jitter: the generated fflop mods carry the random hold (Prp2lnast::Sim_fluid_jitter, set
  // by sim_command), so the front end's output differs from a run without it.
  if (const auto jitter = Prp2lnast::sim_fluid_jitter(); jitter.percent > 0) {
    text += std::format("|sim_fluid_jitter={}:{}", jitter.percent, jitter.seed);
  }
  // lhd sim: the stateful protocol checks (uPass_tolg::set_sim_protocol_checks)
  // are in its graphs only.
  if (uPass_tolg::sim_protocol_checks()) {
    text += "|sim_protocol_checks=1";
  }
  if (opts.sim_elaborate_tests) {
    text += "|sim_elaborate_tests=1";
  }
  if (compile_keeps_checks(opts)) {
    text += "|keep_checks=1";
  }
  text += Prp2lnast::contract_goals_key();
  // Seed identity: scope_name alone is a stem/--top, so two different designs
  // in one workdir would otherwise alias one scope and inherit each other's
  // prior_units — which ghost pruning may then delete from a shared lg: dir.
  for (const auto& f : opts.files) {
    text += std::format("|src:{}", normalized_user_path(f));
  }
  auto sets = opts.sets;
  // This descriptor is persisted and compared byte-for-byte by load_prior;
  // preserve exact option equality rather than replacing it with a digest.
  std::sort(sets.begin(), sets.end());
  for (const auto& [key, value] : sets) {
    // Reporting does not change the compiled graph; toggling --stats must keep
    // the same cache identity now that the flag is stored as lhd.stats.
    // sim.* (the sim command and inou.cgen.sim codegen namespace, every
    // sim.tune.* knob included) is consumed only by sim_command and the sim
    // emit, which runs after the graph pipeline on a private output library
    // (inou_cgen.cpp): it can never change a cached LNAST/LGraph, so flipping a
    // sim knob must not cold-start the front end (sim_profile.md P0.1).
    if (key == "compile.cache" || key == "lhd.stats" || key.starts_with("sim.")) {
      continue;
    }
    text += std::format("|{}={}", key, value);
  }
  for (const auto& d : opts.in_dirs) {
    text += std::format("|in:{}:{}", d.kind, d.path);
  }
  for (const auto& d : opts.ins) {
    text += std::format("|in:{}:{}", d.kind, d.path);
  }
  return text;
}

// ---- lg: library ownership record ---------------------------------------------
// `<lib>/lhd_owners.json`: for each design that saved into the library, the
// modules it held live at its last save and its ROOTS among them (the modules
// none of the others instantiates). It lives WITH the library and is written in
// the same step as the library itself (lg_owners_save), so it always says what
// the library really received -- unlike the compile scope's manifest, which a
// failing compile republishes, or a graph generation, which a compile that
// fails in an emit after saving the library never stores. A module of this
// design's record is a prior unit (its leftovers are prunable and their stale
// instances deferred). Another design's ROOTS are never pruned, and the prune
// keeps whatever a surviving module still instantiates, so everything that
// design's tops reach NOW stays. Claiming all its recorded modules instead
// pinned modules its tops no longer reach (this compile rebuilt a top they
// share): kept leftovers binding a changed interface then refused every
// compile of either design.
constexpr std::string_view kLgOwnersFile = "lhd_owners.json";

struct Lg_record {
  std::set<std::string> roots;
  std::set<std::string> modules;
};
using Lg_owners = std::map<std::string, Lg_record>;  // design -> record

// WHICH design this is: its sorted seed files and inputs, never how the command
// line spells them (their order, a --top, a pipeline --set): the same sources
// are the same design. Each path is taken relative to the library, so a tree
// moved together with its library keeps its record, and hashed, so no path
// leaks into the library.
std::string lg_design_id(const Options& opts, const std::string& lib_path) {
  auto lib = fs::path(livehd::prp_import::abspath_of(lib_path));
  if (!lib.has_filename()) {
    lib = lib.parent_path();  // `lg:L/`
  }
  const auto rel = [&lib](const std::string& p) { return fs::path(livehd::prp_import::abspath_of(p)).lexically_relative(lib).generic_string(); };
  std::vector<std::string> parts;
  for (const auto& f : opts.files) {
    parts.push_back(std::format("src:{}", rel(f)));
  }
  for (const auto& d : opts.in_dirs) {
    parts.push_back(std::format("in:{}:{}", d.kind, rel(d.path)));
  }
  for (const auto& d : opts.ins) {
    parts.push_back(std::format("in:{}:{}", d.kind, rel(d.path)));
  }
  std::sort(parts.begin(), parts.end());
  parts.erase(std::unique(parts.begin(), parts.end()), parts.end());
  std::string text;
  for (const auto& part : parts) {
    text += part + '|';
  }
  return std::format("{:016x}", hash_bytes(text));
}

// An unreadable or foreign-format record (an older schema included) reads as
// empty: ownership then falls back to the compile scope's manifest, and nothing
// is claimed for others.
Lg_owners read_lg_owners(const std::string& lib_path) {
  Lg_owners owners;
  auto text = try_slurp((fs::path(lib_path) / kLgOwnersFile).string());
  if (!text) {
    return owners;
  }
  rapidjson::Document doc;
  doc.Parse(text->data(), text->size());
  if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("schema_version") || !doc["schema_version"].IsInt() || doc["schema_version"].GetInt() != 2
      || !doc.HasMember("designs") || !doc["designs"].IsArray()) {
    return owners;
  }
  const auto names = [](const rapidjson::Value& array, std::set<std::string>& out) {
    for (const auto& m : array.GetArray()) {
      if (!m.IsString()) {
        return false;
      }
      out.emplace(m.GetString());
    }
    return true;
  };
  for (const auto& d : doc["designs"].GetArray()) {
    if (!d.IsObject() || !d.HasMember("design") || !d["design"].IsString() || !d.HasMember("roots") || !d["roots"].IsArray() || !d.HasMember("modules")
        || !d["modules"].IsArray()) {
      return {};
    }
    auto& record = owners[d["design"].GetString()];
    if (!names(d["roots"], record.roots) || !names(d["modules"], record.modules)) {
      return {};
    }
  }
  return owners;
}

void write_lg_owners(const std::string& lib_path, const Lg_owners& owners) {
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  const auto names = [&w](const char* key, const std::set<std::string>& set) {
    w.Key(key);
    w.StartArray();
    for (const auto& m : set) {
      w.String(m.data(), static_cast<rapidjson::SizeType>(m.size()));
    }
    w.EndArray();
  };
  w.StartObject();
  w.Key("schema_version");
  w.Int(2);
  w.Key("designs");
  w.StartArray();
  for (const auto& [design, record] : owners) {
    if (record.modules.empty()) {
      continue;
    }
    w.StartObject();
    write_json_string(w, "design", design);
    names("roots", record.roots);
    names("modules", record.modules);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  std::error_code ec;
  fs::create_directories(lib_path, ec);
  const auto path = fs::path(lib_path) / kLgOwnersFile;
  const auto data = std::string(sb.GetString(), sb.GetSize()) + '\n';
  if (const auto error = livehd::file_utils::write_file_atomic(path.string(), data); error) {
    throw Lhd_error{"config", std::format("could not publish the lg: ownership record {}: {}", path.string(), error.message()), ""};
  }
}

Prior_cache load_prior(const std::string& scope, const std::string& context) {
  Prior_cache prior;
  auto text = try_slurp(scope + "/inventory.json");
  if (!text) {
    return prior;
  }
  rapidjson::Document doc;
  doc.Parse(text->data(), text->size());
  if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("schema_version") || !doc["schema_version"].IsInt() || doc["schema_version"].GetInt() != 5
      || !doc.HasMember("code_salt") || !doc["code_salt"].IsUint64() || doc["code_salt"].GetUint64() != livehd::kCompileSrcSalt || !doc.HasMember("context")
      || !doc["context"].IsString() || context != doc["context"].GetString() || !doc.HasMember("units") || !doc["units"].IsArray()) {
    return prior;
  }
  // Snapshot lengths change on comment edits even when every semantic
  // inventory field stays the same. Keep them with the snapshots.
  const auto sizes = try_slurp(scope + "/pyrope/sizes.json");
  if (!sizes) {
    return {};
  }
  rapidjson::Document lengths;
  lengths.Parse(sizes->data(), sizes->size());
  if (lengths.HasParseError() || !lengths.IsObject()) {
    return {};
  }
  std::map<std::string, uint64_t> by_snapshot;
  for (const auto& entry : lengths.GetObject()) {
    if (!entry.value.IsUint64() || !by_snapshot.emplace(entry.name.GetString(), entry.value.GetUint64()).second) {
      return {};
    }
  }
  for (const auto& u : doc["units"].GetArray()) {
    if (!u.IsObject() || !u.HasMember("name") || !u["name"].IsString() || !u.HasMember("semantic_hash") || !u["semantic_hash"].IsUint64()
        || !u.HasMember("interface_hash") || !u["interface_hash"].IsUint64() || !u.HasMember("snapshot") || !u["snapshot"].IsString() || !u.HasMember("path")
        || !u["path"].IsString() || !u.HasMember("imports") || !u["imports"].IsArray()) {
      return {};
    }
    Prior_unit unit;
    unit.semantic_hash = u["semantic_hash"].GetUint64();
    unit.interface_hash = u["interface_hash"].GetUint64();
    unit.snapshot_file = u["snapshot"].GetString();
    const auto length = by_snapshot.find(unit.snapshot_file);
    if (length == by_snapshot.end()) {
      return {};
    }
    unit.snapshot_bytes = length->second;
    unit.path = u["path"].GetString();
    for (const auto& import : u["imports"].GetArray()) {
      if (!import.IsString()) {
        return {};
      }
      unit.imports.emplace_back(import.GetString());
    }
    if (!u.HasMember("bindings") || !u["bindings"].IsObject()) {
      return {};
    }
    for (const auto& entry : u["bindings"].GetObject()) {
      if (!entry.value.IsString()) {
        return {};
      }
      unit.import_bindings.emplace(entry.name.GetString(), entry.value.GetString());
    }
    const std::string name = u["name"].GetString();
    if (!prior.units.emplace(name, std::move(unit)).second) {
      return {};
    }
  }
  prior.compatible = true;
  return prior;
}

void write_inventory(const std::string& path, const std::string& context, const std::vector<Source_unit>& units) {
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  w.StartObject();
  w.Key("schema_version");
  w.Int(5);
  w.Key("code_salt");
  w.Uint64(livehd::kCompileSrcSalt);
  w.Key("context");
  w.String(context.c_str());
  w.Key("units");
  w.StartArray();
  for (const auto& unit : units) {
    w.StartObject();
    w.Key("name");
    w.String(unit.name.c_str());
    w.Key("path");
    w.String(unit.path.c_str());
    w.Key("semantic_hash");
    w.Uint64(unit.semantic_hash);
    w.Key("interface_hash");
    w.Uint64(unit.interface_hash);
    w.Key("snapshot");
    w.String(unit.snapshot_file.c_str());
    w.Key("imports");
    w.StartArray();
    for (const auto& import : unit.imports) {
      w.String(import.c_str());
    }
    w.EndArray();
    w.Key("bindings");
    w.StartObject();
    for (const auto& [raw, target] : unit.import_bindings) {
      w.Key(raw.c_str());
      w.String(target.c_str());
    }
    w.EndObject();
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    throw Lhd_error{"config", std::format("could not write compile cache inventory {}", path), "check --workdir permissions"};
  }
  ofs.write(sb.GetString(), static_cast<std::streamsize>(sb.GetSize()));
  ofs.put('\n');
  if (!ofs) {
    throw Lhd_error{"config", std::format("failed writing compile cache inventory {}", path), "check --workdir space"};
  }
}

// Failed or killed stores strand pid-suffixed temp trees (`*.new.<pid>`,
// `*.old.<pid>`) that later runs — carrying new pids — would never collect;
// on Backend-scale designs one stranded lg.new is a full library copy. Sweep
// any whose owning process is provably gone.
void collect_stale_temps(const fs::path& dir) {
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const auto name = it->path().filename().string();
    auto pos = name.rfind(".new.");
    if (pos == std::string::npos) {
      pos = name.rfind(".old.");
    }
    if (pos == std::string::npos) {
      continue;
    }
    const auto pid_text = name.substr(pos + 5);
    if (pid_text.empty() || !std::all_of(pid_text.begin(), pid_text.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
      continue;
    }
    const auto pid = static_cast<pid_t>(std::strtol(pid_text.c_str(), nullptr, 10));
    if (pid == ::getpid()) {
      continue;
    }
    errno = 0;
    if (::kill(pid, 0) == 0 || errno != ESRCH) {
      continue;  // the owning store may still be live — leave its temp alone
    }
    std::error_code rm_ec;
    fs::remove_all(it->path(), rm_ec);
  }
}

void replace_dir(const fs::path& fresh, const fs::path& live) {
  try {
    livehd::file_utils::replace_dir_atomic(fresh, live);
  } catch (const std::exception& error) {
    throw Lhd_error{"config", std::format("could not publish compile cache directory {}: {}", live.string(), error.what()), ""};
  }
}

uint64_t graph_interface_hash(const hhds::GraphIO& io) {
  std::string bytes{io.get_name()};
  bytes.push_back('\0');
  auto add = [&](char kind, const auto& pins) {
    for (const auto& p : pins) {
      bytes += std::format("{}|{}|{}|{}|{}|{}", kind, p.name, p.port_id, p.bits, p.unsign ? 1 : 0, p.loop_break ? 1 : 0);
      bytes.push_back('\0');
    }
  };
  add('i', io.get_input_pin_decls());
  add('o', io.get_output_pin_decls());
  return hash_bytes(bytes);
}

// Same ports, in the same order, on the same ids with the same widths: what an
// instance of either binds to.
bool same_declarations(const hhds::GraphIO& a, const hhds::GraphIO& b) {
  const auto same = [](const std::vector<hhds::GraphIO::DeclaredIoPin>& x, const std::vector<hhds::GraphIO::DeclaredIoPin>& y) {
    return std::equal(x.begin(), x.end(), y.begin(), y.end(), [](const auto& p, const auto& q) {
      return p.name == q.name && p.port_id == q.port_id && p.bits == q.bits && p.unsign == q.unsign && p.loop_break == q.loop_break;
    });
  };
  return same(a.get_input_pin_decls(), b.get_input_pin_decls()) && same(a.get_output_pin_decls(), b.get_output_pin_decls());
}

// GraphLibrary::load_merge keeps a body the destination already holds only
// once it is materialized: a lazily loaded body reads as an IO-only stub there,
// so the merged library's copy silently replaced it (another design's module in
// a shared lg: dir came back as this scope's stale snapshot of it). Load every
// held body the merge must keep first.
void materialize_kept_bodies(hhds::GraphLibrary& dst, const std::vector<Graph_row>& merged, const std::set<std::string>& held,
                             const std::set<std::string>& replaced) {
  for (const auto& row : merged) {
    if (!row.has_body || replaced.contains(row.name) || !held.contains(row.name)) {
      continue;
    }
    if (auto io = dst.find_io(row.name); io && io->has_graph()) {
      (void)io->get_graph();
    }
  }
}

std::vector<std::string> graph_inlined_callees(const hhds::Graph& graph) {
  std::vector<std::string> out;
  auto attr = graph.get_input_node().attr(livehd::attrs::legalize_inlined);
  if (!attr.has()) {
    return out;
  }
  std::string_view encoded = attr.get();
  while (!encoded.empty()) {
    const auto end = encoded.find('\n');
    auto name = encoded.substr(0, end);
    if (!name.empty()) {
      out.emplace_back(name);
    }
    if (end == std::string_view::npos) {
      break;
    }
    encoded.remove_prefix(end + 1);
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<Graph_row> graph_rows(hhds::GraphLibrary& lib, const Result& res, bool& digestable) {
  std::vector<Graph_row> rows;
  absl::flat_hash_map<hhds::Gid, livehd::semdiff::Canonical_digest> digest_memo;
  auto resolver = [&](hhds::Gid gid) -> hhds::Graph* {
    if (!lib.has_graph(gid)) {
      return nullptr;
    }
    auto graph = lib.get_graph(gid);
    return graph.get();
  };
  for (const auto gid : lib.all_io_gids()) {
    auto io = lib.find_io(gid);
    if (!io) {
      continue;
    }
    Graph_row row;
    row.name = std::string(io->get_name());
    row.owner = owner_of(row.name, res);
    row.unit_key = key_of(row.owner, res);
    row.interface_hash = graph_interface_hash(*io);
    row.has_body = lib.has_graph(gid);
    if (row.has_body) {
      auto graph = lib.get_graph(gid);
      // One memo for the whole library is load-bearing: the per-call overload
      // re-walks every shared child once per root (O(defs x subtree)), which
      // reached 28 GB RSS on Backend. The batch overload computes every def's
      // Merkle digest once while retaining the identical digest contract.
      auto digest = livehd::semdiff::canonical_digest(graph.get(), resolver, digest_memo);
      if (!digest.valid) {
        // graph_rows checks every definition in the saved library, including
        // each child. A feedback loop need not have a canonical Merkle digest
        // to verify the very same serialized definition on reload.
        row.snapshot_local = true;
        digest = livehd::semdiff::snapshot_digest(graph.get());
      }
      if (!digest.valid) {
        digestable = false;
        return {};
      }
      row.h0 = digest.h0;
      row.h1 = digest.h1;
      row.inlined = graph_inlined_callees(*graph);
    }
    rows.push_back(std::move(row));
  }
  std::sort(rows.begin(), rows.end(), [](const Graph_row& a, const Graph_row& b) { return a.name < b.name; });
  return rows;
}

std::vector<Artifact_file> artifact_files(const fs::path& root) {
  std::vector<Artifact_file> files;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec) || ec) {
      continue;
    }
    const auto rel = fs::relative(it->path(), root, ec);
    if (ec) {
      break;
    }
    if (rel == kLgOwnersFile) {
      continue;  // the library's bookkeeping, not part of what a compile emits
    }
    // Separate error codes: a nested a(b(ec), ec) call lets the outer success
    // clear the inner failure, silently committing a garbage size/mtime row.
    std::error_code size_ec;
    std::error_code time_ec;
    const auto size = it->file_size(size_ec);
    const auto mtime = it->last_write_time(time_ec);
    if (size_ec || time_ec) {
      ec = size_ec ? size_ec : time_ec;
      break;
    }
    files.push_back(
        Artifact_file{.path = rel.generic_string(), .size = static_cast<uint64_t>(size), .mtime = static_cast<int64_t>(mtime.time_since_epoch().count())});
  }
  if (ec) {
    throw Lhd_error{"config", std::format("could not inventory graph artifact {}: {}", root.string(), ec.message()), ""};
  }
  std::sort(files.begin(), files.end(), [](const Artifact_file& a, const Artifact_file& b) { return a.path < b.path; });
  return files;
}

bool safe_artifact_path(std::string_view text) {
  const fs::path path{text};
  if (path.empty() || path.is_absolute()) {
    return false;
  }
  return std::none_of(path.begin(), path.end(), [](const fs::path& part) { return part == ".."; });
}

bool artifact_matches(const fs::path& root, const std::vector<Artifact_file>& expected, bool allow_extra) {
  std::error_code ec;
  for (const auto& row : expected) {
    if (!safe_artifact_path(row.path)) {
      return false;
    }
    const auto path = root / row.path;
    if (!fs::is_regular_file(path, ec) || ec || fs::file_size(path, ec) != row.size || ec
        || static_cast<int64_t>(fs::last_write_time(path, ec).time_since_epoch().count()) != row.mtime || ec) {
      return false;
    }
  }
  if (!allow_extra) {
    try {
      return artifact_files(root).size() == expected.size();
    } catch (...) {
      return false;
    }
  }
  return true;
}

void write_graph_inventory(const std::string& path, const Result& res, const std::vector<Graph_row>& rows, const std::vector<std::shared_ptr<Lnast>>& lnasts,
                           const std::vector<Artifact_file>& files, const std::vector<Stored_diag>& pipeline_diags, bool whole_design_only) {
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  w.StartObject();
  w.Key("schema_version");
  w.Int(8);
  w.Key("whole_design_only");
  w.Bool(whole_design_only);
  w.Key("code_salt");
  w.Uint64(livehd::kCompileSrcSalt);
  w.Key("context");
  w.String(res.compile_cache_context.c_str());
  w.Key("closure_key");
  w.String(res.compile_cache_closure_key.c_str());
  // The closure this generation was built from: a later partial restore
  // measures dirtiness against it, not against the manifest (which a failing
  // compile republishes without storing a generation).
  w.Key("units");
  w.StartArray();
  const absl::flat_hash_map<std::string_view, uint64_t> interfaces(res.compile_cache_unit_interfaces.begin(), res.compile_cache_unit_interfaces.end());
  for (const auto& [unit, key] : res.compile_cache_unit_keys) {
    const auto it = interfaces.find(unit);
    w.StartObject();
    w.Key("name");
    w.String(unit.c_str());
    w.Key("key");
    w.String(key.c_str());
    w.Key("interface_hash");
    w.Uint64(it == interfaces.end() ? 0 : it->second);
    w.EndObject();
  }
  w.EndArray();
  w.Key("lnast_order");
  w.StartArray();
  for (const auto& ln : lnasts) {
    if (ln) {
      w.String(std::string(ln->get_top_module_name()).c_str());
    }
  }
  w.EndArray();
  // Indexed like lnast_order (which skips null entries).
  w.Key("test_units");
  w.StartArray();
  size_t test_index = 0;
  for (const auto& ln : lnasts) {
    if (!ln) {
      continue;
    }
    if (ln->is_test()) {
      w.Uint64(test_index);
    }
    ++test_index;
  }
  w.EndArray();
  w.Key("mints");
  w.StartArray();
  size_t index = 0;
  for (const auto& ln : lnasts) {
    if (!ln) {
      continue;
    }
    if (!ln->get_minters().empty()) {
      w.StartObject();
      w.Key("index");
      w.Uint64(index);
      w.Key("minters");
      w.StartArray();
      for (const auto& minter : ln->get_minters()) {
        w.String(minter.c_str());
      }
      w.EndArray();
      w.EndObject();
    }
    ++index;
  }
  w.EndArray();
  w.Key("graphs");
  w.StartArray();
  for (const auto& row : rows) {
    w.StartObject();
    w.Key("name");
    w.String(row.name.c_str());
    w.Key("owner");
    w.String(row.owner.c_str());
    w.Key("unit_key");
    w.String(row.unit_key.c_str());
    w.Key("interface_hash");
    w.Uint64(row.interface_hash);
    w.Key("has_body");
    w.Bool(row.has_body);
    w.Key("design");
    w.Bool(row.design);
    if (row.has_body) {
      w.Key("h0");
      w.Uint64(row.h0);
      w.Key("h1");
      w.Uint64(row.h1);
    }
    w.Key("inlined");
    w.StartArray();
    for (const auto& callee : row.inlined) {
      w.String(callee.c_str());
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndArray();
  w.Key("pipeline_diags");
  w.StartArray();
  for (const auto& stored : pipeline_diags) {
    w.StartObject();
    w.Key("owner");
    w.String(stored.owner.c_str());
    w.Key("diagnostic");
    write_diag(w, stored.diagnostic);
    w.EndObject();
  }
  w.EndArray();
  w.Key("artifact_files");
  w.StartArray();
  for (const auto& file : files) {
    w.StartObject();
    w.Key("path");
    w.String(file.path.c_str());
    w.Key("size");
    w.Uint64(file.size);
    w.Key("mtime");
    w.Int64(file.mtime);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    throw Lhd_error{"config", std::format("could not write graph cache inventory {}", path), ""};
  }
  ofs.write(sb.GetString(), static_cast<std::streamsize>(sb.GetSize()));
  ofs.put('\n');
  if (!ofs) {
    throw Lhd_error{"config", std::format("failed writing graph cache inventory {}", path), ""};
  }
}

std::optional<Graph_inventory> read_graph_inventory(const Result& res) {
  auto text = try_slurp(res.compile_cache_scope + "/lg/graph_inventory.json");
  if (!text) {
    return std::nullopt;
  }
  rapidjson::Document doc;
  doc.Parse(text->data(), text->size());
  if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("schema_version") || !doc["schema_version"].IsInt() || doc["schema_version"].GetInt() != 8
      || !doc.HasMember("whole_design_only") || !doc["whole_design_only"].IsBool() || !doc.HasMember("code_salt") || !doc["code_salt"].IsUint64()
      || doc["code_salt"].GetUint64() != livehd::kCompileSrcSalt || !doc.HasMember("context") || !doc["context"].IsString()
      || res.compile_cache_context != doc["context"].GetString() || !doc.HasMember("closure_key") || !doc["closure_key"].IsString()
      || !doc.HasMember("lnast_order") || !doc["lnast_order"].IsArray() || !doc.HasMember("graphs") || !doc["graphs"].IsArray()
      || !doc.HasMember("pipeline_diags") || !doc["pipeline_diags"].IsArray() || !doc.HasMember("artifact_files") || !doc["artifact_files"].IsArray()) {
    return std::nullopt;
  }
  Graph_inventory inventory;
  inventory.whole_design_only = doc["whole_design_only"].GetBool();
  inventory.closure_key = doc["closure_key"].GetString();
  if (!doc.HasMember("units") || !doc["units"].IsArray()) {
    return std::nullopt;
  }
  for (const auto& u : doc["units"].GetArray()) {
    if (!u.IsObject() || !u.HasMember("name") || !u["name"].IsString() || !u.HasMember("key") || !u["key"].IsString() || !u.HasMember("interface_hash")
        || !u["interface_hash"].IsUint64()) {
      return std::nullopt;
    }
    inventory.units.insert_or_assign(u["name"].GetString(), Stored_unit{.key = u["key"].GetString(), .interface_hash = u["interface_hash"].GetUint64()});
  }
  for (const auto& name : doc["lnast_order"].GetArray()) {
    if (!name.IsString()) {
      return std::nullopt;
    }
    inventory.lnast_order.emplace_back(name.GetString());
  }
  if (doc.HasMember("test_units")) {
    if (!doc["test_units"].IsArray()) {
      return std::nullopt;
    }
    auto& units = inventory.test_units.emplace();
    for (const auto& index : doc["test_units"].GetArray()) {
      if (!index.IsUint64() || index.GetUint64() >= inventory.lnast_order.size() || (!units.empty() && index.GetUint64() <= units.back())) {
        return std::nullopt;
      }
      units.push_back(index.GetUint64());
    }
  }
  if (!doc.HasMember("mints") || !doc["mints"].IsArray()) {
    return std::nullopt;
  }
  for (const auto& m : doc["mints"].GetArray()) {
    if (!m.IsObject() || !m.HasMember("index") || !m["index"].IsUint64() || m["index"].GetUint64() >= inventory.lnast_order.size() || !m.HasMember("minters")
        || !m["minters"].IsArray() || m["minters"].Empty()) {
      return std::nullopt;
    }
    Stored_mint mint{.index = m["index"].GetUint64(), .minters = {}};
    for (const auto& minter : m["minters"].GetArray()) {
      if (!minter.IsString()) {
        return std::nullopt;
      }
      mint.minters.emplace_back(minter.GetString());
    }
    inventory.mints.push_back(std::move(mint));
  }
  for (const auto& g : doc["graphs"].GetArray()) {
    if (!g.IsObject() || !g.HasMember("name") || !g["name"].IsString() || !g.HasMember("interface_hash") || !g["interface_hash"].IsUint64()
        || !g.HasMember("has_body") || !g["has_body"].IsBool() || !g.HasMember("design") || !g["design"].IsBool() || !g.HasMember("inlined")
        || !g["inlined"].IsArray()) {
      return std::nullopt;
    }
    Graph_row row;
    row.name = g["name"].GetString();
    row.owner = g.HasMember("owner") && g["owner"].IsString() ? g["owner"].GetString() : "";
    row.unit_key = g.HasMember("unit_key") && g["unit_key"].IsString() ? g["unit_key"].GetString() : "";
    row.interface_hash = g["interface_hash"].GetUint64();
    row.has_body = g["has_body"].GetBool();
    row.design = g["design"].GetBool();
    if (row.has_body) {
      if (!g.HasMember("h0") || !g["h0"].IsUint64() || !g.HasMember("h1") || !g["h1"].IsUint64()) {
        return std::nullopt;
      }
      row.h0 = g["h0"].GetUint64();
      row.h1 = g["h1"].GetUint64();
    }
    for (const auto& callee : g["inlined"].GetArray()) {
      if (!callee.IsString()) {
        return std::nullopt;
      }
      row.inlined.emplace_back(callee.GetString());
    }
    if (!std::is_sorted(row.inlined.begin(), row.inlined.end()) || std::adjacent_find(row.inlined.begin(), row.inlined.end()) != row.inlined.end()) {
      return std::nullopt;
    }
    inventory.rows.push_back(std::move(row));
  }
  for (const auto& d : doc["pipeline_diags"].GetArray()) {
    if (!d.IsObject() || !d.HasMember("owner") || !d["owner"].IsString() || !d.HasMember("diagnostic")) {
      return std::nullopt;
    }
    auto diagnostic = read_diag(d["diagnostic"]);
    if (!diagnostic) {
      return std::nullopt;
    }
    inventory.pipeline_diags.push_back(Stored_diag{d["owner"].GetString(), std::move(*diagnostic)});
  }
  for (const auto& f : doc["artifact_files"].GetArray()) {
    if (!f.IsObject() || !f.HasMember("path") || !f["path"].IsString() || !safe_artifact_path(f["path"].GetString()) || !f.HasMember("size")
        || !f["size"].IsUint64() || !f.HasMember("mtime") || !f["mtime"].IsInt64()) {
      return std::nullopt;
    }
    inventory.artifact_files.push_back(Artifact_file{f["path"].GetString(), f["size"].GetUint64(), f["mtime"].GetInt64()});
  }
  if (inventory.artifact_files.empty()) {
    return std::nullopt;
  }
  return inventory;
}

template <typename T>
void write_pod(std::ostream& os, const T& value) {
  os.write(reinterpret_cast<const char*>(&value), sizeof(value));
  if (!os) {
    throw Lhd_error{"config", "failed writing compact compile-cache LNAST", "check --workdir space"};
  }
}

template <typename T>
T read_pod(std::istream& is) {
  T value{};
  is.read(reinterpret_cast<char*>(&value), sizeof(value));
  if (!is) {
    throw Lhd_error{"config", "truncated compact compile-cache LNAST", "the unit will be rebuilt cold"};
  }
  return value;
}

void write_string(std::ostream& os, std::string_view text) {
  write_pod<uint32_t>(os, static_cast<uint32_t>(text.size()));
  os.write(text.data(), static_cast<std::streamsize>(text.size()));
  if (!os) {
    throw Lhd_error{"config", "failed writing compact compile-cache LNAST string", "check --workdir space"};
  }
}

std::string read_string(std::istream& is) {
  const auto size = read_pod<uint32_t>(is);
  if (size > (1U << 28)) {
    throw Lhd_error{"config", "invalid compact compile-cache LNAST string length", "the unit will be rebuilt cold"};
  }
  std::string text(size, '\0');
  is.read(text.data(), static_cast<std::streamsize>(size));
  if (!is) {
    throw Lhd_error{"config", "truncated compact compile-cache LNAST string", "the unit will be rebuilt cold"};
  }
  return text;
}

// File wrappers publish named record layouts during uPass. A restored wrapper
// skips that walk, but a live caller can specialize one of its templates again.
// Store the semantic data with the lowered forest and restore only clean owners.
void save_type_layouts(const fs::path& path, const uPass_detuple_registry* registry) {
  std::ofstream os(path, std::ios::binary | std::ios::trunc);
  // Hash-table iteration order varies between processes. Use stable key order
  // at each level so identical layouts produce the same cache artifact.
  auto write_map = [&](const auto& map, const auto& write_value) {
    std::set<std::string_view> keys;
    for (const auto& entry : map) {
      keys.emplace(entry.first);
    }
    write_pod<uint32_t>(os, keys.size());
    for (auto key : keys) {
      write_string(os, key);
      write_value(map.at(key));
    }
  };
  const uPass_detuple_registry empty;
  const auto& layouts = registry ? *registry : empty;
  write_map(layouts.named_types, [&](const auto& fields) {
    write_pod<uint32_t>(os, fields.size());
    for (const auto& [name, type] : fields) {
      write_string(os, name);
      write_pod<uint8_t>(os, static_cast<uint8_t>(type.kind));
      for (const auto* bound : {&type.max, &type.min}) {
        write_string(os, bound->is_invalid() ? "" : bound->to_pyrope());
      }
      write_pod<uint32_t>(os, type.dimensions.size());
      for (const auto& dim : type.dimensions) {
        write_string(os, dim);
      }
    }
  });
  write_map(layouts.file_imports, [&](const auto& imports) { write_map(imports, [&](const auto& target) { write_string(os, target); }); });
  os.close();
  if (!os) {
    throw Lhd_error{"config", "could not store cached Pyrope type layouts", "check --workdir space"};
  }
}

std::shared_ptr<uPass_detuple_registry> load_type_layouts(const fs::path& path, const std::set<std::string>& owners) {
  auto result = std::make_shared<uPass_detuple_registry>();
  std::ifstream is(path, std::ios::binary);
  const auto count = [&]() {
    const auto n = read_pod<uint32_t>(is);
    if (n > (1U << 24)) {
      throw Lhd_error{"config", "invalid cached Pyrope type layout count", ""};
    }
    return n;
  };
  for (auto n = count(); n; --n) {
    const auto key = read_string(is);
    const auto sep = key.find('\n');
    if (sep == std::string::npos) {
      throw Lhd_error{"config", "invalid cached Pyrope type owner", ""};
    }
    uPass_detuple_registry::Layout fields;
    for (auto f = count(); f; --f) {
      auto& field = fields.emplace_back();
      field.name = read_string(is);
      field.type.kind = static_cast<upass::Kind>(read_pod<uint8_t>(is));
      if (!field.type.valid()) {
        throw Lhd_error{"config", "invalid cached Pyrope field kind", ""};
      }
      for (auto* bound : {&field.type.max, &field.type.min}) {
        if (const auto text = read_string(is); !text.empty()) {
          const auto value = Dlop::from_pyrope(text);
          if (!value || !value->is_integer()) {
            throw Lhd_error{"config", "invalid cached Pyrope field range", ""};
          }
          *bound = *value;
        }
      }
      for (auto d = count(); d; --d) {
        field.type.dimensions.push_back(read_string(is));
      }
    }
    if (owners.contains(key.substr(0, sep))) {
      result->named_types.emplace(key, std::move(fields));
    }
  }
  for (auto n = count(); n; --n) {
    const auto file = read_string(is);
    const bool keep = owners.contains(file);
    for (auto i = count(); i; --i) {
      auto alias = read_string(is);
      auto target = read_string(is);
      if (keep) {
        result->file_imports[file].emplace(std::move(alias), std::move(target));
      }
    }
  }
  if (is.peek() != std::istream::traits_type::eof()) {
    throw Lhd_error{"config", "trailing data in cached Pyrope type layouts", ""};
  }
  return result;
}

void write_compact_node(std::ostream& os, const Lnast& ln, const Lnast_nid& nid) {
  write_pod<uint16_t>(os, static_cast<uint16_t>(ln.get_type(nid)));
  const auto name_id = ln.get_name_id(nid);
  const auto srcid = ln.get_srcid(nid);
  uint8_t flags = 0;
  if (name_id != 0) {
    flags |= 1;
  }
  if (srcid != hhds::SourceId_invalid) {
    flags |= 2;
  }
  write_pod<uint8_t>(os, flags);
  if (name_id != 0) {
    write_pod<int32_t>(os, name_id);
  }
  if (srcid != hhds::SourceId_invalid) {
    write_pod<hhds::SourceId>(os, srcid);
  }
  uint32_t child_count = 0;
  for ([[maybe_unused]] const auto& child : ln.children(nid)) {
    ++child_count;
  }
  write_pod<uint32_t>(os, child_count);
  for (const auto& child : ln.children(nid)) {
    write_compact_node(os, ln, child);
  }
}

// Iterative on purpose: tree.bin is untrusted cache data, and a corrupt file
// encoding a deep single-child chain must surface as the contracted "rebuilt
// cold" refusal, never as a recursion stack overflow.
Lnast_nid read_compact_node(std::istream& is, Lnast& ln, const Lnast_nid& parent, const std::map<int32_t, std::string>& names, uint64_t& node_budget) {
  struct Frame {
    Lnast_nid nid;
    uint32_t remaining;
  };
  Lnast_nid root{};
  std::vector<Frame> stack;
  auto read_one = [&](const Lnast_nid& under) -> void {
    if (node_budget == 0) {
      throw Lhd_error{"config", "compact compile-cache LNAST exceeds its node budget", "the unit will be rebuilt cold"};
    }
    --node_budget;
    const auto type = static_cast<Lnast_ntype::Lnast_ntype_int>(read_pod<uint16_t>(is));
    const auto flags = read_pod<uint8_t>(is);
    int32_t name_id = 0;
    if ((flags & 1) != 0) {
      name_id = read_pod<int32_t>(is);
      if (!names.contains(name_id)) {
        throw Lhd_error{"config", "compact compile-cache LNAST references an unknown name", "the unit will be rebuilt cold"};
      }
    }
    hhds::SourceId srcid = hhds::SourceId_invalid;
    if ((flags & 2) != 0) {
      srcid = read_pod<hhds::SourceId>(is);
    }
    if ((flags & ~uint8_t{3}) != 0) {
      throw Lhd_error{"config", "compact compile-cache LNAST has invalid node flags", "the unit will be rebuilt cold"};
    }
    const auto child_count = read_pod<uint32_t>(is);
    auto nid = under.is_invalid() ? ln.set_root(type) : ln.add_child(under, type);
    if (root.is_invalid()) {
      root = nid;
    }
    if (name_id != 0) {
      ln.set_name(nid, names.at(name_id));
    }
    if (srcid != hhds::SourceId_invalid) {
      ln.set_srcid(nid, srcid);
    }
    if (child_count != 0) {
      stack.push_back(Frame{nid, child_count});
    }
  };
  read_one(parent);
  while (!stack.empty()) {
    auto& top = stack.back();
    if (top.remaining == 0) {
      stack.pop_back();
      continue;
    }
    --top.remaining;
    const auto under = top.nid;  // copy: read_one may grow `stack`
    read_one(under);
  }
  return root;
}

std::string lnast_unit_dir(std::string_view snapshot_file) {
  const auto dot = snapshot_file.rfind('.');
  return std::string(snapshot_file.substr(0, dot));
}

std::string lowered_lnast_dir(size_t index) { return std::format("unit_{:08}", index); }

constexpr std::string_view kCompactLnastMagic{"lhd.cln15"};  // the drive and pad ports of an io entry

// The header pairs the magic with the stored body's semantic hash. The defer
// hit path compares it against the inventory row, so a snapshot that was
// republished without its LNAST (torn store, concurrent writer) can never
// authorize the stale tree: the pairing check is on the artifact itself.
bool compact_lnast_header_valid(const fs::path& dir, uint64_t expected_hash) {
  std::ifstream is(dir / "tree.bin", std::ios::binary);
  std::string got(kCompactLnastMagic.size(), '\0');
  is.read(got.data(), static_cast<std::streamsize>(got.size()));
  if (!is || got != kCompactLnastMagic) {
    return false;
  }
  uint64_t stored_hash = 0;
  is.read(reinterpret_cast<char*>(&stored_hash), sizeof(stored_hash));
  return is && stored_hash == expected_hash;
}

// Compact source maps load lazily by path. If the import closure changes
// snapshot ordinals, the old path will point at a different unit after
// publication. Pin maps for the live trees that move, including streamed
// lambdas. Unopened trees are decoded later from the new directory.
void materialize_source_maps(const Lnast& ln) {
  (void)ln.source_locator().size();
  for (const auto& child : ln.streamed_lambdas()) {
    materialize_source_maps(*child);
  }
}

void save_compact_lnast(const std::shared_ptr<Lnast>& ln, const fs::path& dir, bool metadata_only = false) {
  if (!ln) {
    throw Lhd_error{"config", "cannot store a null compile-cache LNAST", ""};
  }
  fs::create_directories(dir);
  std::ofstream os(dir / "tree.bin", std::ios::binary | std::ios::trunc);
  if (!os.is_open()) {
    throw Lhd_error{"config", std::format("could not write compile-cache LNAST for {}", ln->get_top_module_name()), "check --workdir permissions"};
  }
  std::shared_ptr<Lnast> stub;
  const Lnast* body = ln.get();
  if (metadata_only) {
    stub = std::make_shared<Lnast>(ln->get_top_module_name());
    const auto root = stub->set_root(Lnast_ntype::create_top());
    stub->add_child(root, Lnast_ntype::create_stmts());
    stub->set_simulation_init(ln->get_simulation_init());
    body = stub.get();
  }
  os.write(kCompactLnastMagic.data(), static_cast<std::streamsize>(kCompactLnastMagic.size()));
  write_pod<uint64_t>(os, semantic_hash(*body));
  write_string(os, ln->get_top_module_name());

  uint8_t meta_flags = 0;
  if (ln->is_template()) {
    meta_flags |= 1;
  }
  if (ln->is_verilog_origin()) {
    meta_flags |= 2;
  }
  if (ln->get_skip_timecheck()) {
    meta_flags |= 4;
  }
  if (ln->is_package_unit()) {
    meta_flags |= 8;
  }
  if (ln->get_skip_validcheck()) {
    meta_flags |= 16;  // `::[validcheck=false]`
  }
  if (ln->is_fluid()) {
    meta_flags |= 32;  // A `fluid` lambda (minted handshake ports)
  }
  if (ln->get_skip_fluidcheck()) {
    meta_flags |= 64;  // `::[fluidcheck=false]` (a raw fluid body)
  }
  write_pod<uint8_t>(os, meta_flags);
  write_string(os, ln->get_lambda_kind());
  write_pod<uint8_t>(os, ln->is_test());
  if (ln->is_test()) {
    write_string(os, ln->test_name());
  }
  write_string(os, ln->get_simulation_init());
  write_string(os, ln->get_lg_name());
  // A restored concrete mod/pipe stores a metadata-only body because its
  // authoritative implementation is the cached LGraph. Preserve the leaf ABI
  // scans separately: an empty stub cannot reveal that the child declares
  // registers, and a freshly lowered dirty caller still needs to transitively
  // mint the clock/reset inputs it forwards to that restored child.
  uint8_t tolg_flags = 0;
  if (const auto declares_reg = ln->tolg_declares_reg(); declares_reg.has_value()) {
    tolg_flags |= 1;
    tolg_flags |= *declares_reg ? 2 : 0;
  }
  if (const auto declares_reset_reg = ln->tolg_declares_reset_reg(); declares_reset_reg.has_value()) {
    tolg_flags |= 4;
    tolg_flags |= *declares_reset_reg ? 8 : 0;
  }
  if (const auto declares_clearable = ln->tolg_declares_clearable(); declares_clearable.has_value()) {
    tolg_flags |= 16;
    tolg_flags |= *declares_clearable ? 32 : 0;
  }
  write_pod<uint8_t>(os, tolg_flags);
  uint8_t tolg_abi_flags = 0;
  if (const auto needs_clock = ln->tolg_needs_clock(); needs_clock.has_value()) {
    tolg_abi_flags |= 1;
    tolg_abi_flags |= *needs_clock ? 2 : 0;
  }
  if (const auto needs_reset = ln->tolg_needs_reset(); needs_reset.has_value()) {
    tolg_abi_flags |= 4;
    tolg_abi_flags |= *needs_reset ? 8 : 0;
  }
  if (const auto activation = ln->tolg_activation_capable(); activation.has_value()) {
    tolg_abi_flags |= 16;
    tolg_abi_flags |= *activation ? 32 : 0;
  }
  if (ln->is_blackbox()) {
    tolg_abi_flags |= 64;
  }
  if (ln->asserts().value_or(false)) {
    tolg_abi_flags |= 128;
  }
  write_pod<uint8_t>(os, tolg_abi_flags);
  write_pod<uint8_t>(os, ln->tolg_holds_checks() ? 1 : 0);
  // The registry-derived Clear facts (a restored stub cannot
  // rediscover the clearable state of its descendants, nor its minted clear).
  uint8_t tolg_clear_flags = 0;
  if (const auto clear_down = ln->tolg_clear_down(); clear_down.has_value()) {
    tolg_clear_flags |= 1;
    tolg_clear_flags |= *clear_down ? 2 : 0;
  }
  if (const auto needs_clear = ln->tolg_needs_clear(); needs_clear.has_value()) {
    tolg_clear_flags |= 4;
    tolg_clear_flags |= *needs_clear ? 8 : 0;
  }
  write_pod<uint8_t>(os, tolg_clear_flags);
  // The local valid-port facts (a restored stub cannot rescan its
  // body); "\x00" marks an absent value.
  write_string(os, ln->tolg_valid_summary().has_value() ? *ln->tolg_valid_summary() : std::string(1, '\0'));
  write_string(os, ln->tolg_valid_ports().has_value() ? *ln->tolg_valid_ports() : std::string(1, '\0'));
  auto write_strings = [&](const std::vector<std::string>& strings) {
    write_pod<uint32_t>(os, static_cast<uint32_t>(strings.size()));
    for (const auto& text : strings) {
      write_string(os, text);
    }
  };
  write_strings(ln->get_generics());
  write_strings(ln->get_generic_defaults());
  write_strings(ln->get_external_modules());
  write_strings(ln->get_imported_packages());
  auto write_string_map = [&](const auto& values) {
    std::map<std::string, std::string> ordered(values.begin(), values.end());
    write_pod<uint32_t>(os, static_cast<uint32_t>(ordered.size()));
    for (const auto& [key, value] : ordered) {
      write_string(os, key);
      write_string(os, value);
    }
  };
  write_string_map(ln->get_package_const_exprs());
  write_string_map(ln->get_package_const_types());
  write_string_map(ln->get_io_type_names());
  write_string_map(ln->get_ssa_demoted());

  const auto& pubs = ln->get_pub_list();
  write_pod<uint32_t>(os, static_cast<uint32_t>(pubs.size()));
  for (const auto& pub : pubs) {
    write_string(os, pub.name);
    write_string(os, pub.kind);
    write_pod<hhds::SourceId>(os, pub.srcid);
    write_string(os, pub.lg);
  }

  const auto& pub_values = ln->get_pub_values();
  write_pod<uint32_t>(os, static_cast<uint32_t>(pub_values.size()));
  for (const auto& [name, value] : pub_values) {
    write_string(os, name);
    write_string(os, value);
  }

  // Every Lnast_io_entry field rides: a restored unit skips upass.ssa, so
  // whatever is not stored here is simply gone for a dirty caller (a template
  // without its deferred bound texts specializes a width-less port; a comb
  // without has_default refuses a call that omits the defaulted input).
  auto write_io = [&](const Lnast_io_entry& entry) {
    write_string(os, entry.name);
    write_pod<int64_t>(os, entry.bits);
    const bool wide = entry.wide_range_min && entry.wide_range_max;
    uint8_t flags = 0;
    flags |= entry.is_signed ? 1 : 0;
    flags |= entry.is_ref ? 2 : 0;
    flags |= entry.is_varargs ? 4 : 0;
    flags |= entry.has_range ? 8 : 0;
    flags |= entry.has_default ? 16 : 0;
    flags |= entry.elem_signed ? 32 : 0;
    flags |= wide ? 64 : 0;
    write_pod<uint8_t>(os, flags);
    // The `Clock`/`Reset` class rides the kind word's second byte.
    write_pod<int32_t>(os, static_cast<int32_t>(entry.kind) | (static_cast<int32_t>(entry.sig) << 8) | (entry.elem_bool ? (1 << 16) : 0));
    write_pod<int64_t>(os, entry.stages_min);
    write_pod<int64_t>(os, entry.stages_max);
    write_string(os, entry.type_name);
    write_string(os, entry.drive);
    write_string(os, entry.pad);
    write_pod<int64_t>(os, entry.range_min);
    write_pod<int64_t>(os, entry.range_max);
    if (wide) {
      write_string(os, entry.wide_range_min->to_pyrope());
      write_string(os, entry.wide_range_max->to_pyrope());
    }
    write_pod<int64_t>(os, entry.array_size);
    write_pod<int32_t>(os, entry.elem_bits);
    write_pod<uint32_t>(os, static_cast<uint32_t>(entry.inner_dims.size()));
    for (const auto dim : entry.inner_dims) {
      write_pod<int64_t>(os, dim);
    }
    write_string(os, entry.bound_max_text);
    write_string(os, entry.bound_min_text);
  };
  const auto& io = ln->io_meta();
  write_pod<uint32_t>(os, static_cast<uint32_t>(io.inputs.size()));
  for (const auto& entry : io.inputs) {
    write_io(entry);
  }
  write_pod<uint32_t>(os, static_cast<uint32_t>(io.outputs.size()));
  for (const auto& entry : io.outputs) {
    write_io(entry);
  }

  const auto& bw = ln->bw_meta().ranges;
  if (metadata_only) {
    write_pod<uint32_t>(os, 0);
  } else {
    // Ordered copy: absl hash iteration is per-process randomized and would
    // make tree.bin byte-nondeterministic for an identical LNAST.
    std::map<std::string, BitwidthEntry> ordered(bw.begin(), bw.end());
    write_pod<uint32_t>(os, static_cast<uint32_t>(ordered.size()));
    for (const auto& [name, entry] : ordered) {
      write_string(os, name);
      write_pod<int64_t>(os, entry.min);
      write_pod<int64_t>(os, entry.max);
      write_pod<uint8_t>(os, entry.unbounded ? 1 : 0);
    }
  }

  std::map<int32_t, std::string> names;
  for (const auto& nid : body->depth_preorder()) {
    const auto id = body->get_name_id(nid);
    if (id != 0) {
      names.try_emplace(id, body->get_name(nid));
    }
  }
  write_pod<uint32_t>(os, static_cast<uint32_t>(names.size()));
  for (const auto& [id, name] : names) {
    write_pod<int32_t>(os, id);
    write_string(os, name);
  }
  write_compact_node(os, *body, body->get_root());
  os.close();
  if (!os) {
    throw Lhd_error{"config", std::format("failed closing compile-cache LNAST for {}", ln->get_top_module_name()), "check --workdir space"};
  }
  if (!metadata_only) {
    ln->source_locator().save(dir.string());
    const auto& streamed = ln->streamed_lambdas();
    if (!streamed.empty()) {
      std::ofstream siblings(dir / "streamed.bin", std::ios::binary | std::ios::trunc);
      if (!siblings.is_open()) {
        throw Lhd_error{"config", std::format("could not store streamed lambda index for {}", ln->get_top_module_name()), ""};
      }
      write_pod<uint32_t>(siblings, static_cast<uint32_t>(streamed.size()));
      for (std::size_t i = 0; i < streamed.size(); ++i) {
        write_string(siblings, streamed[i]->get_top_module_name());
        save_compact_lnast(streamed[i], dir / std::format("streamed_{:08}", i));
      }
      siblings.close();
      if (!siblings) {
        throw Lhd_error{"config", std::format("failed closing streamed lambda index for {}", ln->get_top_module_name()), ""};
      }
    }
  }
}

std::shared_ptr<Lnast> load_compact_lnast(const std::string& dir, std::string_view expected_name, std::optional<uint64_t> expected_hash) {
  std::ifstream is(fs::path(dir) / "tree.bin", std::ios::binary);
  if (!is.is_open()) {
    throw Lhd_error{"config", std::format("missing compact compile-cache LNAST in {}", dir), "the unit will be rebuilt cold"};
  }
  std::string got(kCompactLnastMagic.size(), '\0');
  is.read(got.data(), static_cast<std::streamsize>(got.size()));
  if (!is || got != kCompactLnastMagic) {
    throw Lhd_error{"config", std::format("invalid compact compile-cache LNAST in {}", dir), "the unit will be rebuilt cold"};
  }
  const auto header_hash = read_pod<uint64_t>(is);
  if (expected_hash && header_hash != *expected_hash) {
    throw Lhd_error{"config", std::format("compact LNAST no longer matches the captured source {}", expected_name), "rerun with a separate --workdir"};
  }
  const auto name = read_string(is);
  if (name != expected_name) {
    throw Lhd_error{"config", std::format("compile-cache LNAST '{}' does not match expected '{}'", name, expected_name), "the unit will be rebuilt cold"};
  }
  auto ln = std::make_shared<Lnast>(name);

  const auto meta_flags = read_pod<uint8_t>(is);
  if ((meta_flags & ~uint8_t{127}) != 0) {
    throw Lhd_error{"config", "compact compile-cache LNAST has invalid metadata flags", "the unit will be rebuilt cold"};
  }
  ln->set_template((meta_flags & 1) != 0);
  ln->set_verilog_origin((meta_flags & 2) != 0);
  ln->set_skip_timecheck((meta_flags & 4) != 0);
  ln->set_package_unit((meta_flags & 8) != 0);
  ln->set_skip_validcheck((meta_flags & 16) != 0);
  ln->set_fluid((meta_flags & 32) != 0);
  ln->set_skip_fluidcheck((meta_flags & 64) != 0);
  ln->set_lambda_kind(read_string(is));
  if (read_pod<uint8_t>(is) != 0) {
    ln->set_test_name(read_string(is));
  }
  const auto simulation_init = read_string(is);
  ln->set_lg_name(read_string(is));
  const auto tolg_flags = read_pod<uint8_t>(is);
  if ((tolg_flags & ~uint8_t{63}) != 0 || ((tolg_flags & 2) != 0 && (tolg_flags & 1) == 0) || ((tolg_flags & 8) != 0 && (tolg_flags & 4) == 0)
      || ((tolg_flags & 32) != 0 && (tolg_flags & 16) == 0)) {
    throw Lhd_error{"config", "compact compile-cache LNAST has invalid tolg flags", "the unit will be rebuilt cold"};
  }
  if ((tolg_flags & 1) != 0) {
    ln->set_tolg_declares_reg((tolg_flags & 2) != 0);
  }
  if ((tolg_flags & 4) != 0) {
    ln->set_tolg_declares_reset_reg((tolg_flags & 8) != 0);
  }
  if ((tolg_flags & 16) != 0) {
    ln->set_tolg_declares_clearable((tolg_flags & 32) != 0);
  }
  const auto tolg_abi_flags = read_pod<uint8_t>(is);
  if (((tolg_abi_flags & 2) != 0 && (tolg_abi_flags & 1) == 0) || ((tolg_abi_flags & 8) != 0 && (tolg_abi_flags & 4) == 0)
      || ((tolg_abi_flags & 32) != 0 && (tolg_abi_flags & 16) == 0)) {
    throw Lhd_error{"config", "compact compile-cache LNAST has invalid transitive tolg flags", "the unit will be rebuilt cold"};
  }
  if ((tolg_abi_flags & 1) != 0) {
    ln->set_tolg_needs_clock((tolg_abi_flags & 2) != 0);
  }
  if ((tolg_abi_flags & 4) != 0) {
    ln->set_tolg_needs_reset((tolg_abi_flags & 8) != 0);
  }
  if ((tolg_abi_flags & 16) != 0) {
    ln->set_tolg_activation_capable((tolg_abi_flags & 32) != 0);
  }
  ln->set_blackbox((tolg_abi_flags & 64) != 0);
  if ((tolg_abi_flags & 128) != 0) {
    ln->set_asserts(true);
  }
  ln->set_tolg_holds_checks(read_pod<uint8_t>(is) != 0);
  const auto tolg_clear_flags = read_pod<uint8_t>(is);
  if ((tolg_clear_flags & ~uint8_t{15}) != 0 || ((tolg_clear_flags & 2) != 0 && (tolg_clear_flags & 1) == 0)
      || ((tolg_clear_flags & 8) != 0 && (tolg_clear_flags & 4) == 0)) {
    throw Lhd_error{"config", "compact compile-cache LNAST has invalid clear flags", "the unit will be rebuilt cold"};
  }
  if ((tolg_clear_flags & 1) != 0) {
    ln->set_tolg_clear_down((tolg_clear_flags & 2) != 0);
  }
  if ((tolg_clear_flags & 4) != 0) {
    ln->set_tolg_needs_clear((tolg_clear_flags & 8) != 0);
  }
  if (auto valid_summary = read_string(is); valid_summary != std::string_view("\0", 1)) {
    ln->set_tolg_valid_summary(std::move(valid_summary));
  }
  if (auto valid_ports = read_string(is); valid_ports != std::string_view("\0", 1)) {
    ln->set_tolg_valid_ports(std::move(valid_ports));
  }
  auto read_strings = [&]() {
    const auto count = read_pod<uint32_t>(is);
    if (count > (1U << 20)) {
      throw Lhd_error{"config", "invalid compact compile-cache string-vector count", "the unit will be rebuilt cold"};
    }
    std::vector<std::string> strings;
    strings.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      strings.push_back(read_string(is));
    }
    return strings;
  };
  ln->set_generics(read_strings());
  ln->set_generic_defaults(read_strings());
  for (const auto& value : read_strings()) {
    ln->add_external_module(value);
  }
  for (const auto& value : read_strings()) {
    ln->add_imported_package(value);
  }
  auto read_string_map = [&]() {
    const auto count = read_pod<uint32_t>(is);
    if (count > (1U << 26)) {
      throw Lhd_error{"config", "invalid compact compile-cache string-map count", "the unit will be rebuilt cold"};
    }
    absl::flat_hash_map<std::string, std::string> values;
    values.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      auto key = read_string(is);
      auto value = read_string(is);
      if (!values.emplace(std::move(key), std::move(value)).second) {
        throw Lhd_error{"config", "duplicate compact compile-cache string-map key", "the unit will be rebuilt cold"};
      }
    }
    return values;
  };
  ln->set_package_const_exprs(read_string_map());
  ln->set_package_const_types(read_string_map());
  for (const auto& [port, alias] : read_string_map()) {
    ln->add_io_type_name(port, alias);
  }
  for (auto& [demoted, base] : read_string_map()) {
    ln->note_ssa_demoted(demoted, std::move(base));
  }

  struct Pub_record {
    std::string name;
    std::string kind;
    hhds::SourceId srcid;
    std::string lg;
  };
  std::vector<Pub_record> pubs;
  const auto pub_count = read_pod<uint32_t>(is);
  if (pub_count > (1U << 20)) {
    throw Lhd_error{"config", "invalid compact compile-cache pub count", "the unit will be rebuilt cold"};
  }
  pubs.reserve(pub_count);
  for (uint32_t i = 0; i < pub_count; ++i) {
    pubs.push_back({read_string(is), read_string(is), read_pod<hhds::SourceId>(is), read_string(is)});
  }

  const auto pub_value_count = read_pod<uint32_t>(is);
  if (pub_value_count > (1U << 26)) {
    throw Lhd_error{"config", "invalid compact compile-cache pub-value count", "the unit will be rebuilt cold"};
  }
  std::vector<std::pair<std::string, std::string>> pub_values;
  pub_values.reserve(pub_value_count);
  for (uint32_t i = 0; i < pub_value_count; ++i) {
    pub_values.emplace_back(read_string(is), read_string(is));
  }
  ln->set_pub_values(std::move(pub_values));

  auto read_io = [&]() {
    Lnast_io_entry entry;
    entry.name = read_string(is);
    entry.bits = read_pod<int64_t>(is);
    const auto flags = read_pod<uint8_t>(is);
    if ((flags & ~uint8_t{127}) != 0) {
      throw Lhd_error{"config", "invalid compact compile-cache IO flags", "the unit will be rebuilt cold"};
    }
    entry.is_signed = (flags & 1) != 0;
    entry.is_ref = (flags & 2) != 0;
    entry.is_varargs = (flags & 4) != 0;
    entry.has_range = (flags & 8) != 0;
    entry.has_default = (flags & 16) != 0;
    entry.elem_signed = (flags & 32) != 0;
    const auto kind_w = read_pod<int32_t>(is);
    entry.kind = static_cast<Io_kind>(kind_w & 0xff);
    entry.sig = static_cast<Io_sig>((kind_w >> 8) & 0xff);
    entry.elem_bool = (kind_w & (1 << 16)) != 0;
    entry.stages_min = read_pod<int64_t>(is);
    entry.stages_max = read_pod<int64_t>(is);
    entry.type_name = read_string(is);
    entry.drive = read_string(is);
    entry.pad = read_string(is);
    entry.range_min = read_pod<int64_t>(is);
    entry.range_max = read_pod<int64_t>(is);
    if ((flags & 64) != 0) {
      const auto wmin = Dlop::from_pyrope(read_string(is));
      const auto wmax = Dlop::from_pyrope(read_string(is));
      if (!wmin || !wmax || !wmin->is_integer() || !wmax->is_integer()) {
        throw Lhd_error{"config", "invalid compact compile-cache IO range", "the unit will be rebuilt cold"};
      }
      entry.wide_range_min = *wmin;
      entry.wide_range_max = *wmax;
    }
    entry.array_size = read_pod<int64_t>(is);
    entry.elem_bits = read_pod<int32_t>(is);
    const auto inner_count = read_pod<uint32_t>(is);
    if (inner_count > 64) {
      throw Lhd_error{"config", "invalid compact compile-cache IO dimension count", "the unit will be rebuilt cold"};
    }
    entry.inner_dims.reserve(inner_count);
    for (uint32_t i = 0; i < inner_count; ++i) {
      entry.inner_dims.push_back(read_pod<int64_t>(is));
    }
    entry.bound_max_text = read_string(is);
    entry.bound_min_text = read_string(is);
    return entry;
  };
  auto read_io_vector = [&](std::vector<Lnast_io_entry>& entries) {
    const auto count = read_pod<uint32_t>(is);
    if (count > (1U << 24)) {
      throw Lhd_error{"config", "invalid compact compile-cache IO count", "the unit will be rebuilt cold"};
    }
    entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      entries.push_back(read_io());
    }
  };
  read_io_vector(ln->io_meta().inputs);
  read_io_vector(ln->io_meta().outputs);
  ln->io_meta().invalidate_index();

  const auto bw_count = read_pod<uint32_t>(is);
  if (bw_count > (1U << 27)) {
    throw Lhd_error{"config", "invalid compact compile-cache bitwidth count", "the unit will be rebuilt cold"};
  }
  for (uint32_t i = 0; i < bw_count; ++i) {
    const auto bw_name = read_string(is);
    BitwidthEntry entry;
    entry.min = read_pod<int64_t>(is);
    entry.max = read_pod<int64_t>(is);
    entry.unbounded = read_pod<uint8_t>(is) != 0;
    ln->bw_meta().ranges.emplace(bw_name, entry);
  }

  std::map<int32_t, std::string> names;
  const auto name_count = read_pod<uint32_t>(is);
  if (name_count > (1U << 26)) {
    throw Lhd_error{"config", "invalid compact compile-cache name count", "the unit will be rebuilt cold"};
  }
  for (uint32_t i = 0; i < name_count; ++i) {
    const auto id = read_pod<int32_t>(is);
    if (id == 0 || !names.emplace(id, read_string(is)).second) {
      throw Lhd_error{"config", "invalid compact compile-cache name table", "the unit will be rebuilt cold"};
    }
  }
  uint64_t node_budget = 1ULL << 32;
  (void)read_compact_node(is, *ln, Lnast_nid{}, names, node_budget);
  if (is.peek() != std::char_traits<char>::eof()) {
    throw Lhd_error{"config", "trailing data in compact compile-cache LNAST", "the unit will be rebuilt cold"};
  }
  ln->set_simulation_init(simulation_init);
  if (semantic_hash(*ln) != header_hash) {
    throw Lhd_error{"config", "compact compile-cache LNAST does not match its header hash", "the unit will be rebuilt cold"};
  }
  (void)ln->source_locator().load_lazy(dir);
  for (auto& pub : pubs) {
    ln->add_pub(pub.name, pub.kind, pub.srcid, pub.lg);
  }
  if (std::ifstream siblings(fs::path(dir) / "streamed.bin", std::ios::binary); siblings.is_open()) {
    const auto count = read_pod<uint32_t>(siblings);
    if (count > (1U << 20)) {
      throw Lhd_error{"config", "invalid streamed lambda count", "the unit will be rebuilt cold"};
    }
    for (uint32_t i = 0; i < count; ++i) {
      const auto sibling_name = read_string(siblings);
      ln->add_streamed_lambda(load_compact_lnast((fs::path(dir) / std::format("streamed_{:08}", i)).string(), sibling_name));
    }
    if (siblings.peek() != std::char_traits<char>::eof()) {
      throw Lhd_error{"config", "trailing data in streamed lambda index", "the unit will be rebuilt cold"};
    }
  }
  return ln;
}

void hardlink_tree(const fs::path& src, const fs::path& dst) {
  std::error_code ec;
  fs::create_directories(dst, ec);
  if (ec) {
    throw Lhd_error{"config", std::format("could not create compile-cache directory {}: {}", dst.string(), ec.message()), ""};
  }
  for (fs::recursive_directory_iterator it(src, ec), end; !ec && it != end; it.increment(ec)) {
    const auto rel = fs::relative(it->path(), src, ec);
    if (ec) {
      break;
    }
    const auto target = dst / rel;
    if (it->is_directory()) {
      fs::create_directories(target, ec);
    } else if (it->is_regular_file()) {
      fs::create_hard_link(it->path(), target, ec);
    }
    if (ec) {
      break;
    }
  }
  if (ec) {
    throw Lhd_error{"config", std::format("could not reuse compile-cache unit {}: {}", src.string(), ec.message()), ""};
  }
}

void copy_tree_files(const fs::path& src, const fs::path& dst) {
  std::error_code ec;
  fs::create_directories(dst, ec);
  if (ec) {
    throw Lhd_error{"config", std::format("could not create compile-cache directory {}: {}", dst.string(), ec.message()), ""};
  }
  for (fs::recursive_directory_iterator it(src, ec), end; !ec && it != end; it.increment(ec)) {
    const auto rel = fs::relative(it->path(), src, ec);
    if (ec) {
      break;
    }
    const auto target = dst / rel;
    if (it->is_directory()) {
      fs::create_directories(target, ec);
    } else if (it->is_regular_file()) {
#if defined(__APPLE__)
      if (::clonefile(it->path().c_str(), target.c_str(), 0) == 0) {
        continue;  // APFS copy-on-write clone: independently mutable, O(1)
      }
#endif
      fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, ec);
      if (!ec) {
        std::error_code read_ec;
        const auto mtime = fs::last_write_time(it->path(), read_ec);
        if (read_ec) {
          ec = read_ec;  // never stamp a garbage timestamp: it poisons artifact_matches forever
        } else {
          fs::last_write_time(target, mtime, ec);
        }
      }
    }
    if (ec) {
      break;
    }
  }
  if (ec) {
    throw Lhd_error{"config", std::format("could not snapshot graph library {}: {}", src.string(), ec.message()), ""};
  }
}

void materialize_artifact_files(const fs::path& src, const fs::path& dst, const std::vector<Artifact_file>& files) {
  std::error_code ec;
  fs::create_directories(dst, ec);
  if (ec) {
    throw Lhd_error{"config", std::format("could not create graph artifact directory {}: {}", dst.string(), ec.message()), ""};
  }
  for (const auto& row : files) {
    if (!safe_artifact_path(row.path)) {
      throw Lhd_error{"config", "unsafe path in graph artifact inventory", "the cache generation will be refused"};
    }
    const auto from = src / row.path;
    const auto to = dst / row.path;
    fs::create_directories(to.parent_path(), ec);
    if (ec) {
      break;
    }
#if defined(__APPLE__)
    if (::clonefile(from.c_str(), to.c_str(), 0) == 0) {
      continue;
    }
#endif
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (ec) {
      break;
    }
    std::error_code read_ec;
    const auto mtime = fs::last_write_time(from, read_ec);
    if (read_ec) {
      ec = read_ec;
      break;
    }
    fs::last_write_time(to, mtime, ec);
    if (ec) {
      break;
    }
  }
  if (ec) {
    throw Lhd_error{"config", std::format("could not materialize graph artifact {}: {}", dst.string(), ec.message()), ""};
  }
}

void store_cache(Options& opts, Result& res, const std::string& scope, const std::string& context, const std::vector<Source_unit>& units,
                 const Prior_cache& prior) {
  const std::string suffix = std::format(".new.{}", static_cast<long>(::getpid()));
  auto publish_inventory = [&] {
    const auto inv_tmp = scope + "/inventory.json" + suffix;
    write_inventory(inv_tmp, context, units);
    if (::rename(inv_tmp.c_str(), (scope + "/inventory.json").c_str()) != 0) {
      throw Lhd_error{"config", std::format("could not atomically publish {}/inventory.json", scope), "check --workdir permissions"};
    }
  };
  auto publish_lengths = [&](const fs::path& dir) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.StartObject();
    for (const auto& unit : units) {
      writer.Key(unit.snapshot_file.c_str());
      writer.Uint64(unit.bytes.size());
    }
    writer.EndObject();
    const auto file = (dir / "sizes.json").string();
    if (const auto error = livehd::file_utils::write_file_atomic(file, std::string_view{buffer.GetString(), buffer.GetSize()})) {
      throw Lhd_error{"config", std::format("could not publish snapshot lengths {}: {}", file, error.message()), ""};
    }
  };
  auto write_snapshot = [&](const Source_unit& unit, const fs::path& path) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      throw Lhd_error{"config", std::format("could not write compile snapshot for {}", unit.path), ""};
    }
    ofs.write(unit.bytes.data(), static_cast<std::streamsize>(unit.bytes.size()));
    ofs.close();
    if (!ofs) {
      throw Lhd_error{"config", std::format("failed writing compile snapshot for {}", unit.path), ""};
    }
  };

  // The manifest is the commit point. When the logical-unit layout is stable,
  // replace only changed objects and publish the new inventory last. Readers
  // racing an object replacement either see the old complete generation or
  // refuse the transient mismatch; no run needs 1,108 new hardlinks merely to
  // record a comment in one file.
  bool stable_layout = prior.compatible && prior.units.size() == units.size();
  if (stable_layout) {
    for (const auto& unit : units) {
      const auto old = prior.units.find(unit.name);
      if (old == prior.units.end() || old->second.snapshot_file != unit.snapshot_file) {
        stable_layout = false;
        break;
      }
    }
  }
  if (stable_layout) {
    bool inventory_changed = false;
    bool lengths_changed = false;
    for (const auto& unit : units) {
      const auto& old = prior.units.at(unit.name);
      lengths_changed |= old.snapshot_bytes != unit.bytes.size();
      // A comment can change the snapshot without changing any manifest
      // field. Compare the recorded metadata before republishing the file.
      inventory_changed |= old.semantic_hash != unit.semantic_hash || old.interface_hash != unit.interface_hash || old.path != unit.path
                           || old.imports != unit.imports || old.import_bindings != unit.import_bindings;
      // ORDER IS LOAD-BEARING: publish the compact LNAST before its source
      // snapshot. A crash between the two then leaves NEW tree + OLD snapshot,
      // which the hit path refuses (byte mismatch -> honest reparse). The
      // reverse tearing (NEW snapshot + OLD tree) would byte-match the user's
      // edit and validate the stale tree against the old inventory row -- a
      // permanent silent false hit.
      if (!unit.exact_prior_match) {
        const fs::path live = fs::path(scope) / "ln" / lnast_unit_dir(old.snapshot_file);
        const fs::path temp = live.string() + suffix;
        std::error_code unit_ec;
        fs::remove_all(temp, unit_ec);
        save_compact_lnast(unit.lnast, temp);
        replace_dir(temp, live);
      }
      if (!unit.exact_snapshot_match) {
        const fs::path live = fs::path(scope) / "pyrope" / old.snapshot_file;
        const fs::path temp = live.string() + suffix;
        write_snapshot(unit, temp);
        if (::rename(temp.c_str(), live.c_str()) != 0) {
          throw Lhd_error{"config", std::format("could not atomically publish compile snapshot for {}", unit.path), ""};
        }
      }
    }
    if (lengths_changed) {
      publish_lengths(scope + "/pyrope");
    }
    if (inventory_changed) {
      publish_inventory();
    }
    (void)opts;
    (void)res;
    return;
  }

  const fs::path py_new = scope + "/pyrope" + suffix;
  const fs::path ln_new = scope + "/ln" + suffix;
  std::error_code ec;
  fs::remove_all(py_new, ec);
  fs::remove_all(ln_new, ec);
  fs::create_directories(py_new, ec);
  if (ec) {
    throw Lhd_error{"config", std::format("could not create compile snapshot {}: {}", py_new.string(), ec.message()), ""};
  }
  fs::create_directories(ln_new, ec);
  if (ec) {
    throw Lhd_error{"config", std::format("could not create compile LNAST cache {}: {}", ln_new.string(), ec.message()), ""};
  }
  std::atomic_size_t next{0};
  std::mutex error_mu;
  std::exception_ptr error;
  auto store_one = [&]() {
    while (true) {
      const auto index = next.fetch_add(1);
      if (index >= units.size()) {
        return;
      }
      {
        std::lock_guard guard(error_mu);
        if (error) {
          return;
        }
      }
      try {
        const auto& unit = units[index];
        std::error_code unit_ec;
        const auto old = prior.units.find(unit.name);
        const auto old_snapshot = old == prior.units.end() ? fs::path{} : fs::path(scope) / "pyrope" / old->second.snapshot_file;
        const auto new_snapshot = py_new / unit.snapshot_file;
        if (unit.exact_snapshot_match && old != prior.units.end() && fs::is_regular_file(old_snapshot, unit_ec) && !unit_ec) {
          fs::create_hard_link(old_snapshot, new_snapshot, unit_ec);
          if (unit_ec) {
            throw Lhd_error{"config", std::format("could not reuse compile snapshot for {}: {}", unit.path, unit_ec.message()), ""};
          }
        } else {
          write_snapshot(unit, new_snapshot);
        }

        const auto unit_dir = lnast_unit_dir(unit.snapshot_file);
        if (unit.exact_prior_match && old != prior.units.end()) {
          if (unit.lnast && old->second.snapshot_file != unit.snapshot_file) {
            materialize_source_maps(*unit.lnast);
          }
          hardlink_tree(fs::path(scope) / "ln" / lnast_unit_dir(old->second.snapshot_file), ln_new / unit_dir);
        } else {
          save_compact_lnast(unit.lnast, ln_new / unit_dir);
        }
      } catch (...) {
        std::lock_guard guard(error_mu);
        if (!error) {
          error = std::current_exception();
        }
        return;
      }
    }
  };
  const auto worker_count = std::min<size_t>(8, std::max<size_t>(1, std::thread::hardware_concurrency()));
  livehd::run_workers(worker_count, [&](size_t) { store_one(); });
  if (error) {
    // Do not strand multi-gigabyte temp trees in the persistent scope: later
    // runs carry a different pid suffix and would never collect these.
    fs::remove_all(py_new, ec);
    fs::remove_all(ln_new, ec);
    std::rethrow_exception(error);
  }
  // ln/ before pyrope/ for the same tearing reason as the stable path above:
  // a crash between the two renames must leave the OLD snapshots in place so
  // the next run misses honestly instead of pairing new bytes with old trees.
  publish_lengths(py_new);
  replace_dir(ln_new, scope + "/ln");
  replace_dir(py_new, scope + "/pyrope");

  publish_inventory();
  (void)opts;
  (void)res;
}

}  // namespace

Pyrope_closure discover_pyrope(const std::vector<std::string>& seeds) {
  Eprp_var var;
  Dependents importers;
  Pyrope_closure result;
  auto units = capture_closure(seeds, var, nullptr, {}, importers, &result.edges);
  for (auto& u : units) {
    result.sources.push_back({std::move(u.name), std::move(u.path), std::move(u.bytes)});
  }
  return result;
}

// The uncached frontend and LEC use the same package binding and parse order
// as incremental compilation. Parsing can run independently after discovery.
void parse_pyrope_sources(Eprp_var& var, Result& res, const std::vector<std::string>& seeds) {
  Phase_timer phase(res, "inou.prp");
  res.recipe_steps.emplace_back("inou.prp files:" + join_csv(seeds));
  Dependents importers;
  auto units = capture_closure(seeds, var, nullptr, {}, importers);
  std::vector<std::exception_ptr> errors(units.size());
  std::atomic<size_t> next{0};
  const auto workers = std::min({units.size(), size_t{16}, std::max<size_t>(1, std::thread::hardware_concurrency())});
  if (workers != 0) {
    livehd::run_workers(workers, [&](size_t) {
      for (auto i = next.fetch_add(1); i < units.size(); i = next.fetch_add(1)) {
        auto& u = units[i];
        try {
          Prp2lnast converter(u.path, u.name, u.bytes, u.import_bindings);
          u.lnast = converter.get_lnast();
        } catch (...) {
          errors[i] = std::current_exception();
        }
      }
    });
  }
  for (size_t i = 0; i < units.size(); ++i) {
    if (errors[i]) {
      std::rethrow_exception(errors[i]);
    }
    units[i].lnast->rehome_name_pool(Lnast::active_name_pool());
    var.add(std::move(units[i].lnast));
  }
}

std::string compile_cache_scope_name(const Options& opts, const std::vector<std::string>& seed_files) { return scope_name(opts, seed_files); }

size_t compile_cache_parse_sources(Options& opts, Result& res, Eprp_var& var, const std::vector<std::string>& seed_files,
                                   std::vector<Compile_source>* deferred) {
  if (seed_files.empty()) {
    return 0;
  }
  const auto scope = std::format("{}/incr/scopes/compile/{}", opts.workdir, scope_name(opts, seed_files));
  const auto context = context_descriptor(opts);
  res.compile_cache_scope = scope;
  res.compile_cache_context = context;
  ensure_dir(scope);
  collect_stale_temps(scope);
  collect_stale_temps(fs::path(scope) / "pyrope");
  collect_stale_temps(fs::path(scope) / "ln");

  Prior_cache prior;
  {
    Phase_timer phase(res, "compile.cache.lookup");
    prior = load_prior(scope, context);
  }
  if (!prior.compatible && fs::exists(scope + "/inventory.json")) {
    ++res.compile_cache.refused;
  }
  // The manifest is republished by EVERY compile that gets past the parse, a
  // failing one included, so once an edit that drops a unit from the import
  // closure failed (a typo in the importer) it no longer names that unit
  // although the library still holds its modules. The library's own ownership
  // record covers those (lg_owners_load appends it).
  res.compile_cache_prior_units.clear();
  for (const auto& [name, row] : prior.units) {
    res.compile_cache_prior_units.push_back(name);
  }
  std::vector<Source_unit> units;
  Dependents imports;
  {
    Phase_timer phase(res, "compile.cache.sync");
    units = capture_closure(seed_files, var, prior.compatible ? &prior : nullptr, scope, imports);
  }

  auto load_prior_unit = [&](const std::string& name, const Prior_unit& row) -> std::shared_ptr<Lnast> {
    if (auto found = prior.lnasts.find(name); found != prior.lnasts.end()) {
      return found->second;
    }
    try {
      auto ln = load_compact_lnast(scope + "/ln/" + lnast_unit_dir(row.snapshot_file), name, row.semantic_hash);
      prior.lnasts.emplace(name, ln);
      return ln;
    } catch (...) {
      return {};
    }
  };

  {
    Phase_timer phase(res, "inou.prp");
    const bool trace_units = livehd::sim::event_path() != nullptr;
    for (auto& unit : units) {
      bool hit = false;
      if (unit.snapshot_unavailable) {
        ++res.compile_cache.refused;
      }
      if (prior.compatible) {
        const auto row = prior.units.find(unit.name);
        if (row != prior.units.end() && unit.reuse_parse) {
          // The complete snapshot matched byte for byte, and any appended
          // lines have no tokens. A Tier-B-only consumer does not
          // deserialize the cached forest: the header probe checks the stored
          // tree's OWN semantic hash against the inventory row, so a torn or
          // concurrently-republished generation can never pair new bytes with
          // a stale tree; the full artifact is decoded only when needed.
          if (compact_lnast_header_valid(fs::path(scope) / "ln" / lnast_unit_dir(row->second.snapshot_file), row->second.semantic_hash)
              && (deferred || (unit.lnast = load_prior_unit(unit.name, row->second)))) {
            unit.semantic_hash = row->second.semantic_hash;
            unit.interface_hash = row->second.interface_hash;
            unit.exact_prior_match = true;
            unit.exact_interface_match = true;
            hit = true;
          } else {
            // The user's bytes match the preserved snapshot, so a missing or
            // mismatched cached forest is cache damage, not a source edit.
            // Refuse it explicitly and recover by parsing the captured bytes.
            ++res.compile_cache.refused;
          }
        }
      }
      if (hit) {
        if (trace_units) {
          livehd::sim::sim_event("unit_hit", hash_bytes(unit.name), hash_bytes(unit.bytes), unit.semantic_hash);
        }
        ++res.compile_cache.hits;
        continue;
      }
      const auto t0 = std::chrono::steady_clock::now();
      Prp2lnast converter(unit.path, unit.name, unit.bytes, unit.import_bindings);
      unit.lnast = converter.get_lnast();
      unit.semantic_hash = semantic_hash(*unit.lnast);
      unit.interface_hash = source_interface_hash(*unit.lnast);
      if (prior.compatible) {
        const auto row = prior.units.find(unit.name);
        // Decode the prior tree only when a digest proposes a hit: both
        // consumers below require their hash to match first, so a real edit
        // (both hashes differ — the common case) never pays the full decode.
        const bool digest_hit
            = row != prior.units.end() && (row->second.semantic_hash == unit.semantic_hash || row->second.interface_hash == unit.interface_hash);
        auto ln = digest_hit ? load_prior_unit(unit.name, row->second) : std::shared_ptr<Lnast>{};
        // The digest only proposes a comment-only semantic hit. The exact,
        // ordered type/name traversal decides, so a digest collision can only
        // cause this comparison -- never stale graph restoration.
        unit.exact_prior_match = row != prior.units.end() && ln && row->second.semantic_hash == unit.semantic_hash && semantic_identical(*unit.lnast, *ln);
        unit.exact_interface_match
            = row != prior.units.end() && ln && row->second.interface_hash == unit.interface_hash && interface_identical(*unit.lnast, *ln);
      }
      const std::chrono::duration<double, std::milli> dt = std::chrono::steady_clock::now() - t0;
      res.compile_cache.redone_ms += dt.count();
      if (trace_units) {
        livehd::sim::sim_event("unit_parse", hash_bytes(unit.name), hash_bytes(unit.bytes), unit.semantic_hash);
      }
      ++res.compile_cache.misses;
    }
  }

  res.compile_cache_closure_key = closure_key(units);
  const auto unit_keys = unit_body_keys(units);
  res.compile_cache_unit_keys.assign(unit_keys.begin(), unit_keys.end());
  res.compile_cache_unit_interfaces.clear();
  for (const auto& unit : units) {
    res.compile_cache_unit_interfaces.emplace_back(unit.name, unit.interface_hash);
  }
  std::map<std::string, std::set<std::string>> inlined_dependents;
  const auto inventory = read_graph_inventory(res);
  if (inventory) {
    for (const auto& row : inventory->rows) {
      if (row.inlined.empty()) {
        continue;
      }
      const auto caller = owner_of(row.name, res);
      if (caller.empty()) {
        continue;
      }
      for (const auto& callee_name : row.inlined) {
        if (const auto callee = owner_of(callee_name, res); !callee.empty()) {
          inlined_dependents[callee].insert(caller);
        }
      }
    }
  }
  // An edited unit whose clear-flood shape moved (clear_flood_shape)
  // re-lowers what it imports. Decoding the prior tree is paid only for edited
  // units, never on the all-clean path.
  std::set<std::string> clear_roots;
  if (prior.compatible) {
    for (const auto& unit : units) {
      if (unit.exact_prior_match || !unit.lnast) {
        continue;
      }
      const auto row = prior.units.find(unit.name);
      if (row == prior.units.end()) {
        continue;
      }
      const auto old = load_prior_unit(unit.name, row->second);
      if (!old || clear_flood_shape(*old) != clear_flood_shape(*unit.lnast)) {
        clear_roots.insert(unit.name);
      }
    }
  }
  // The hidden valid ports are bounded at restore time
  // (compile_cache_restore_graphs), which needs what each unit may call.
  {
    std::map<std::string, std::vector<std::string>> imported;
    for (const auto& unit : units) {
      imported[unit.name];
    }
    for (const auto& [target, importers] : imports) {
      for (const auto& importer : importers) {
        imported[importer].push_back(target);
      }
    }
    res.compile_cache_imports.assign(imported.begin(), imported.end());
  }
  if (prior.compatible) {
    std::map<std::string, Unit_match> manifest_match;
    for (const auto& unit : units) {
      if (prior.units.contains(unit.name)) {
        manifest_match.emplace(unit.name, Unit_match{.body = unit.exact_prior_match, .interface = unit.exact_interface_match});
      }
    }
    res.compile_cache_clean_units = clean_units(units, manifest_match, prior.units.size(), imports, inlined_dependents, clear_roots);
  } else {
    res.compile_cache_clean_units.clear();
  }
  if (inventory && !res.compile_cache_clean_units.empty()) {
    // A unit is restored FROM the stored graph generation, which can be older
    // than the manifest: a compile that fails past the parse republishes the
    // manifest but stores no generation. After `leaf` changed its ports in
    // such a failing compile, the fixed compile saw `leaf` and its importer
    // `mid` clean against the manifest and restored mid's generation body,
    // whose instance still bound leaf's OLD port ids -- a silent rewire. So a
    // unit must also be clean against the generation (digests: the restore
    // compares each owner's body key the same way).
    std::map<std::string, Unit_match> generation_match;
    for (const auto& unit : units) {
      if (const auto it = inventory->units.find(unit.name); it != inventory->units.end()) {
        generation_match.emplace(unit.name,
                                 Unit_match{.body = it->second.key == unit_keys.at(unit.name), .interface = it->second.interface_hash == unit.interface_hash});
      }
    }
    const auto generation_clean = clean_units(units, generation_match, inventory->units.size(), imports, inlined_dependents, clear_roots);
    const std::set<std::string> keep(generation_clean.begin(), generation_clean.end());
    std::erase_if(res.compile_cache_clean_units, [&keep](const std::string& unit) { return !keep.contains(unit); });
  }

  if (!deferred) {
    for (auto& unit : units) {
      var.add(unit.lnast);
    }
  } else {
    // Keep precisely the dirty transitive cone live, not merely the directly
    // edited roots. An unchanged importer of a changed unit must elaborate
    // again even though its own source bytes hit Tier A. Clean owners are
    // supplied as compact post-upass metadata by Tier B.
    const std::set<std::string> clean(res.compile_cache_clean_units.begin(), res.compile_cache_clean_units.end());
    for (auto& unit : units) {
      if (clean.contains(unit.name)) {
        if (unit.lnast) {
          var.add(unit.lnast);  // retain a freshly parsed, semantically unchanged edit
        }
        continue;
      }
      if (!unit.lnast) {
        const auto row = prior.units.find(unit.name);
        if (row != prior.units.end()) {
          unit.lnast = load_prior_unit(unit.name, row->second);
        }
      }
      if (!unit.lnast) {
        // A compact body that passed the cheap header probe but cannot be
        // decoded is cache damage. Recover from the already-captured hermetic
        // bytes and republish this Tier-A unit instead of trusting the body.
        ++res.compile_cache.refused;
        if (unit.exact_prior_match) {
          unit.exact_prior_match = false;
          --res.compile_cache.hits;
          ++res.compile_cache.misses;
        }
        Prp2lnast converter(unit.path, unit.name, unit.bytes, unit.import_bindings);
        unit.lnast = converter.get_lnast();
        unit.semantic_hash = semantic_hash(*unit.lnast);
        unit.interface_hash = source_interface_hash(*unit.lnast);
      }
      var.add(unit.lnast);
    }
  }

  try {
    Phase_timer phase(res, "compile.cache.store");
    store_cache(opts, res, scope, context, units, prior);
  } catch (...) {
    ++res.compile_cache.store_failed;
    throw;
  }
  if (deferred) {
    deferred->reserve(units.size());
    for (auto& unit : units) {
      deferred->push_back({unit.name, unit.path, scope + "/ln/" + lnast_unit_dir(unit.snapshot_file), std::move(unit.bytes), unit.semantic_hash,
                           std::move(unit.import_bindings)});
    }
  }
  return units.size();
}

// Reconstruct the cold source order. A partial graph restore supplies its
// own post-upass trees for replaced roots, including streamed lambdas.
static void materialize_sources(Result& res, Eprp_var& var, const std::vector<Compile_source>& sources, const std::set<std::string>& replaced) {
  absl::flat_hash_map<std::string, std::shared_ptr<Lnast>> fresh;
  for (const auto& ln : var.lnasts) {
    fresh.emplace(ln->get_top_module_name(), ln);
  }
  std::vector<std::shared_ptr<Lnast>> ordered;
  std::optional<Phase_timer> decode;
  for (const auto& source : sources) {
    if (replaced.contains(source.name)) {
      continue;
    }
    if (const auto it = fresh.find(source.name); it != fresh.end()) {
      ordered.push_back(it->second);
      continue;
    }
    if (!decode) {
      decode.emplace(res, "compile.cache.load_source_trees");
    }
    try {
      ordered.push_back(load_compact_lnast(source.tree_dir, source.name, source.semantic_hash));
    } catch (const Lhd_error&) {
      // The captured bytes remain authoritative even if another writer
      // replaced the compact tree after the scan or its payload is damaged.
      ++res.compile_cache.refused;
      Prp2lnast converter(source.path, source.name, source.bytes, source.import_bindings);
      auto ln = converter.get_lnast();
      if (semantic_hash(*ln) != source.semantic_hash) {
        throw Lhd_error{"config", std::format("source cache inventory disagrees with the captured bytes of {}", source.path),
                        "rerun with a separate --workdir or --set lhd.incremental=false"};
      }
      --res.compile_cache.hits;
      ++res.compile_cache.misses;
      ordered.push_back(std::move(ln));
    }
  }
  var.lnasts = std::move(ordered);
}

void compile_cache_materialize_sources(Result& res, Eprp_var& var, const std::vector<Compile_source>& sources) { materialize_sources(res, var, sources, {}); }

bool compile_cache_restore_lg_artifact(Result& res, const std::string& lib_path, Eprp_var* design) {
  if (res.compile_cache_scope.empty() || res.compile_cache_closure_key.empty() || res.compile_cache_clean_units.size() != res.compile_cache_unit_keys.size()
      || res.compile_cache_unit_keys.empty()) {
    return false;
  }
  Phase_timer phase(res, "compile.cache.lg_artifact");
  auto expected = read_graph_inventory(res);
  if (!expected || expected->closure_key != res.compile_cache_closure_key) {
    return false;
  }
  const fs::path cached = fs::path(res.compile_cache_scope) / "lg";
  if (!artifact_matches(cached, expected->artifact_files, true)) {
    ++res.compile_cache.refused;
    return false;
  }
  if (!artifact_matches(lib_path, expected->artifact_files, false)) {
    // Wholesale replace_dir may only claim a directory this scope exclusively
    // owns. A shared emit lg: dir with files outside our inventory (another
    // compile's modules) falls back to the normal path, which merges into the
    // loaded library and prunes with ownership scoping. So does a generation
    // stored from a shared library: its snapshot also holds another design's
    // modules, as they were then, and the swap would silently revert whatever
    // that design rebuilt since.
    if (std::any_of(expected->rows.begin(), expected->rows.end(), [](const Graph_row& row) { return row.has_body && !row.design; })) {
      return false;
    }
    {
      std::error_code probe_ec;
      if (fs::exists(lib_path, probe_ec) && !probe_ec) {
        try {
          std::set<std::string> allowed;
          for (const auto& row : expected->artifact_files) {
            allowed.insert(row.path);
          }
          for (const auto& row : artifact_files(lib_path)) {
            if (!allowed.contains(row.path)) {
              return false;
            }
          }
        } catch (...) {
          return false;
        }
      }
    }
    const fs::path fresh = lib_path + std::format(".new.{}", static_cast<long>(::getpid()));
    std::error_code ec;
    fs::remove_all(fresh, ec);
    try {
      materialize_artifact_files(cached, fresh, expected->artifact_files);
      if (!artifact_matches(fresh, expected->artifact_files, false)) {
        fs::remove_all(fresh, ec);
        ++res.compile_cache.refused;
        return false;
      }
      // The ownership record is not part of the artifact: carry the library's
      // own across the swap (this design's entry already describes the modules
      // restored, the state its last save left).
      const auto owners = read_lg_owners(lib_path);
      replace_dir(fresh, lib_path);
      if (!owners.empty()) {
        write_lg_owners(lib_path, owners);
      }
    } catch (...) {
      fs::remove_all(fresh, ec);
      ++res.compile_cache.refused;
      return false;
    }
  }
  res.compile_cache.hits += std::count_if(expected->rows.begin(), expected->rows.end(), [](const Graph_row& row) { return row.has_body && row.design; });
  if (design != nullptr) {
    auto& library = livehd::Hhds_graph_library::instance(lib_path);
    for (const auto& row : expected->rows) {
      if (row.has_body && row.design) {
        if (auto io = library.find_io(row.name)) {
          if (auto graph = io->get_graph()) {
            design->add(std::move(graph));
          }
        }
      }
    }
  }
  // Every source unit is clean here, so pass.formal runs over nothing in this
  // process: the stored set IS the cold set.
  replay_pipeline_diags(*expected);
  return true;
}

std::string compile_cache_sim_artifact_key(const Options& opts, const Result& res, std::string_view test_selector) {
  if (!opts.incremental || res.compile_cache_scope.empty() || res.compile_cache_closure_key.empty()) {
    return {};
  }
  std::string raw;
  raw += "v3|";
  raw += kSimArtifactSalt;
  raw += '|';
  raw += res.compile_cache_closure_key;
  raw += "|top=";
  raw += opts.top;
  raw += "|obs=";
  raw += opts.sim_observe ? "1" : "0";
  raw += "|bc=";
  raw += opts.sim_dump_bitcode ? "1" : "0";
  // Positional order determines the selected source when several files have tests.
  for (const auto& file : opts.files) {
    raw += std::format("|src={}:{}", file.size(), file);
  }
  raw += "|test=";
  raw += test_selector;
  // Source closure keys cover parsed files. A library can be republished at
  // the same path with the same interface and different simulation metadata.
  for (const auto* inputs : {&opts.ins, &opts.in_dirs}) {
    for (const auto& input : *inputs) {
      const auto digest = steps::hash_path(input.path);
      if (digest == 0) {
        return {};
      }
      raw += std::format("|{}:{:016x}", input.kind, digest);
    }
  }
  auto sets = opts.sets;
  std::ranges::sort(sets);
  for (const auto& [k, v] : sets) {
    // Skip runtime/testbench-only options that do not affect DUT kernel objects or dut.json.
    if (k == "sim.eval_counts" || k == "sim.vcd" || k == "sim.vcd_fake_delay" || k == "sim.init_zero" || k == "sim.warn_undefined" || k == "sim.stop_after_fail"
        || k == "lhd.jobs" || k.starts_with("sim.checkpoint") || k == "sim.learn" || k.starts_with("sim.tune.profile_")) {
      continue;
    }
    raw += '|';
    raw += k;
    raw += '=';
    raw += v;
  }
  const auto add_env = [&](std::string_view name, const char* val) {
    if (val != nullptr) {
      raw += '|';
      raw += name;
      raw += '=';
      raw += val;
    }
  };
  add_env("LHD_SIM_LNAST_CHUNK", livehd::debug::env<"LHD_SIM_LNAST_CHUNK">());
  add_env("LHD_SIM_LNAST_REGION", livehd::debug::env<"LHD_SIM_LNAST_REGION">());
  add_env("LHD_SIM_LNAST_GATE", livehd::debug::env<"LHD_SIM_LNAST_GATE">());
  add_env("LHD_SIM_LNAST_NO_GUARD", livehd::debug::env<"LHD_SIM_LNAST_NO_GUARD">());
  add_env("LHD_SIM_LNAST_NO_LANES", livehd::debug::env<"LHD_SIM_LNAST_NO_LANES">());
  add_env("LHD_SIM_LNAST_NO_VN", livehd::debug::env<"LHD_SIM_LNAST_NO_VN">());
  add_env("LHD_SIM_LNAST_KEEP_DEAD", livehd::debug::env<"LHD_SIM_LNAST_KEEP_DEAD">());
  add_env("LHD_SIM_LNAST_NO_DEDUP_CUT", livehd::debug::env<"LHD_SIM_LNAST_NO_DEDUP_CUT">());
  add_env("LHD_SIM_LNAST_NO_CONST_BIND", livehd::debug::env<"LHD_SIM_LNAST_NO_CONST_BIND">());
  // Every other codegen knob the DUT objects depend on (the lnast_llvm tape/kernel cutter and the cgen LLVM
  // shaping passes), so a developer A/B run under a changed LHD_SIM_* never restores the other configuration's objects.
  add_env("LHD_SIM_LNAST_GATE_WORDS", livehd::debug::env<"LHD_SIM_LNAST_GATE_WORDS">());
  add_env("LHD_SIM_LNAST_LATE_PUBLISH", livehd::debug::env<"LHD_SIM_LNAST_LATE_PUBLISH">());
  add_env("LHD_SIM_LNAST_NO_CHAIN", livehd::debug::env<"LHD_SIM_LNAST_NO_CHAIN">());
  add_env("LHD_SIM_LNAST_NO_LANE_STORE", livehd::debug::env<"LHD_SIM_LNAST_NO_LANE_STORE">());
  add_env("LHD_SIM_LNAST_NO_PEEL", livehd::debug::env<"LHD_SIM_LNAST_NO_PEEL">());
  add_env("LHD_SIM_LNAST_NO_UNROLL", livehd::debug::env<"LHD_SIM_LNAST_NO_UNROLL">());
  add_env("LHD_SIM_LNAST_ORDER", livehd::debug::env<"LHD_SIM_LNAST_ORDER">());
  add_env("LHD_SIM_LNAST_REGION_COST", livehd::debug::env<"LHD_SIM_LNAST_REGION_COST">());
  add_env("LHD_SIM_LNAST_REGION_MIN", livehd::debug::env<"LHD_SIM_LNAST_REGION_MIN">());
  add_env("LHD_SIM_LNAST_REGION_NAMES", livehd::debug::env<"LHD_SIM_LNAST_REGION_NAMES">());
  add_env("LHD_SIM_LNAST_UNROLL", livehd::debug::env<"LHD_SIM_LNAST_UNROLL">());
  add_env("LHD_SIM_LLVM_ARGS", livehd::debug::env<"LHD_SIM_LLVM_ARGS">());
  add_env("LHD_SIM_LLVM_BRANCH_CROSS", livehd::debug::env<"LHD_SIM_LLVM_BRANCH_CROSS">());
  add_env("LHD_SIM_LLVM_BRANCH_MIN", livehd::debug::env<"LHD_SIM_LLVM_BRANCH_MIN">());
  add_env("LHD_SIM_LLVM_EMIT_OPT", livehd::debug::env<"LHD_SIM_LLVM_EMIT_OPT">());
  add_env("LHD_SIM_LLVM_LIKELY_UPDATE", livehd::debug::env<"LHD_SIM_LLVM_LIKELY_UPDATE">());
  add_env("LHD_SIM_LLVM_NO_ADDR_SELECT", livehd::debug::env<"LHD_SIM_LLVM_NO_ADDR_SELECT">());
  add_env("LHD_SIM_LLVM_NO_ARM_LOADS", livehd::debug::env<"LHD_SIM_LLVM_NO_ARM_LOADS">());
  add_env("LHD_SIM_LLVM_NO_ARRAY_CARRY", livehd::debug::env<"LHD_SIM_LLVM_NO_ARRAY_CARRY">());
  add_env("LHD_SIM_LLVM_NO_BRANCH", livehd::debug::env<"LHD_SIM_LLVM_NO_BRANCH">());
  add_env("LHD_SIM_LLVM_NO_RESET_SPLIT", livehd::debug::env<"LHD_SIM_LLVM_NO_RESET_SPLIT">());
  add_env("LHD_SIM_LLVM_NO_SCOPE_SINK", livehd::debug::env<"LHD_SIM_LLVM_NO_SCOPE_SINK">());
  add_env("LHD_SIM_LLVM_NO_SINK", livehd::debug::env<"LHD_SIM_LLVM_NO_SINK">());
  add_env("LHD_SIM_LLVM_REMAT_DIST", livehd::debug::env<"LHD_SIM_LLVM_REMAT_DIST">());
  add_env("LHD_SIM_LLVM_RESET_CALLS", livehd::debug::env<"LHD_SIM_LLVM_RESET_CALLS">());
  add_env("LHD_SIM_LLVM_SHRINK", livehd::debug::env<"LHD_SIM_LLVM_SHRINK">());
  add_env("LHD_SIM_LLVM_WORD_ABI", livehd::debug::env<"LHD_SIM_LLVM_WORD_ABI">());
  return std::format("{:016x}", hash_bytes(raw));
}

std::optional<std::vector<livehd::sim::Dut>> compile_cache_restore_sim_artifact(std::string_view key, Result& res, const std::string& simdir) {
  if (key.empty() || res.compile_cache_clean_units.size() != res.compile_cache_unit_keys.size() || res.compile_cache_unit_keys.empty()) {
    return std::nullopt;
  }
  if (livehd::debug::env<"LHD_SIM_LNAST_TIME">() != nullptr) {
    return std::nullopt;
  }
  Phase_timer phase(res, "compile.cache.sim_artifact");
  const fs::path cache_file = fs::path(simdir) / ".sim_dut_cache.txt";
  const auto text = livehd::file_utils::read_file(cache_file.string());
  if (!text) {
    return std::nullopt;
  }
  std::istringstream in(*text);
  std::string stored_key;
  std::string recipe_step;
  if (!std::getline(in, stored_key) || !std::getline(in, recipe_step)) {
    return std::nullopt;
  }
  if (stored_key != key) {
    return std::nullopt;
  }
  std::vector<livehd::sim::Dut> duts;
  std::string line;
  std::error_code ec;
  while (std::getline(in, line)) {
    if (line.empty()) {
      continue;
    }
    const auto tab = line.find('\t');
    if (tab == std::string::npos) {
      return std::nullopt;
    }
    const std::string name = line.substr(0, tab);
    const uint64_t exp_size = std::strtoull(line.c_str() + tab + 1, nullptr, 10);
    const fs::path p = fs::path(simdir) / name;
    ec.clear();
    const auto sz = fs::file_size(p, ec);
    if (ec || sz != exp_size) {
      return std::nullopt;
    }
    constexpr std::string_view suffix = ".dut.json";
    if (name.ends_with(suffix)) {
      auto dut = livehd::sim::read_dut(simdir, std::string_view(name).substr(0, name.size() - suffix.size()));
      if (!dut) {
        return std::nullopt;
      }
      duts.push_back(std::move(*dut));
    }
  }
  if (duts.empty() || !fs::exists(fs::path(simdir) / "manifest.json", ec) || ec) {
    return std::nullopt;
  }
  if (!recipe_step.empty()) {
    res.recipe_steps.push_back(recipe_step);
  }
  return duts;
}

void compile_cache_store_sim_artifact(std::string_view key, const Result& res, const std::string& simdir, const std::vector<std::string>& emitted_files) {
  if (key.empty()) {
    return;
  }
  std::string recipe_step;
  for (auto it = res.recipe_steps.rbegin(); it != res.recipe_steps.rend(); ++it) {
    if (it->starts_with("pass.lnast_sim ")) {
      recipe_step = *it;
      break;
    }
  }
  std::vector<std::pair<std::string, uint64_t>> files;
  std::error_code ec;
  for (const auto& name : emitted_files) {
    const auto sz = fs::file_size(fs::path(simdir) / name, ec);
    if (ec) {
      return;
    }
    files.emplace_back(name, sz);
  }
  if (files.empty()) {
    return;
  }
  std::ranges::sort(files);
  std::string out = std::format("{}\n{}\n", key, recipe_step);
  for (const auto& [name, sz] : files) {
    out += std::format("{}\t{}\n", name, sz);
  }
  const fs::path dst = fs::path(simdir) / ".sim_dut_cache.txt";
  const fs::path tmp = fs::path(simdir) / std::format(".sim_dut_cache.{}.tmp", static_cast<long>(::getpid()));
  std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
  if (!ofs) {
    return;
  }
  ofs.write(out.data(), static_cast<std::streamsize>(out.size()));
  ofs.close();
  if (ofs) {
    fs::rename(tmp, dst, ec);
  }
  if (ec) {
    fs::remove(tmp, ec);
  }
}

Graph_restore compile_cache_restore_graphs(Result& res, Eprp_var& var, const std::string& lib_path, const std::vector<Compile_source>* deferred,
                                           std::string_view top, bool retain_lnasts, const std::function<bool()>& reuse_duts) {
  if (res.compile_cache_scope.empty() || res.compile_cache_closure_key.empty()) {
    return Graph_restore::miss;
  }
  Phase_timer phase(res, "compile.cache.lg_lookup");
  auto expected = read_graph_inventory(res);
  if (!expected) {
    return Graph_restore::miss;
  }
  const std::set<std::string> clean(res.compile_cache_clean_units.begin(), res.compile_cache_clean_units.end());
  const bool full_clean = expected->closure_key == res.compile_cache_closure_key && clean.size() == res.compile_cache_unit_keys.size();
  res.compile_cache_overlay_graphs.clear();
  if (!full_clean && expected->whole_design_only) {
    return Graph_restore::miss;
  }
  auto refuse = [&](std::string_view reason, std::string_view unit = {}) {
    ++res.compile_cache.refused;
    livehd::diag::info("compile.cache", "graph-restore-refused", "io").msg("{}{}", reason, unit).emit();
    return Graph_restore::miss;
  };
  try {
    std::vector<std::shared_ptr<Lnast>> restored_forest;
    if (full_clean && retain_lnasts) {
      const auto dir = fs::path(res.compile_cache_scope) / "lg/lowered_ln";
      if (expected->test_units) {
        // The graph restore already supplies the compiled DUTs. Only the
        // test roots need their lowered trees in memory for simulator setup.
        restored_forest.reserve(expected->test_units->size());
        for (const auto i : *expected->test_units) {
          auto test = load_compact_lnast((dir / lowered_lnast_dir(i)).string(), expected->lnast_order[i]);
          if (!test->is_test()) {
            return refuse("cached test identity changed: ", expected->lnast_order[i]);
          }
          restored_forest.push_back(std::move(test));
        }
      } else {
        for (size_t i = 0; i < expected->lnast_order.size(); ++i) {
          auto unit = load_compact_lnast((dir / lowered_lnast_dir(i)).string(), expected->lnast_order[i]);
          if (unit->is_test()) {
            restored_forest.push_back(std::move(unit));
          }
        }
      }
      // When the final native DUTs are reusable, setup only consumes the lowered
      // test roots. Leave the persisted graph generation unopened.
      if (reuse_duts && reuse_duts()) {
        var.lnasts = std::move(restored_forest);
        res.compile_cache.hits += std::ranges::count_if(expected->rows, [](const auto& row) { return row.has_body && row.design; });
        replay_pipeline_diags(*expected);
        return Graph_restore::sim_artifacts;
      }
    }
    check_ir_body_magic(res.compile_cache_scope + "/lg", "graph_", kHhdsGraphBodyMagic, "compile cache lg:");
    auto& cache = livehd::Hhds_graph_library::instance(res.compile_cache_scope + "/lg");
    bool digestable = true;
    auto actual = graph_rows(cache, res, digestable);
    if (!digestable || actual.size() != expected->rows.size()) {
      return refuse("graph inventory size or digest changed");
    }
    for (size_t i = 0; i < actual.size(); ++i) {
      const auto& a = actual[i];
      const auto& e = expected->rows[i];
      if ((!full_clean && a.snapshot_local) || a.name != e.name || a.interface_hash != e.interface_hash || a.has_body != e.has_body || a.h0 != e.h0
          || a.h1 != e.h1 || a.inlined != e.inlined) {
        return refuse("graph differs from its inventory: ", a.name);
      }
      // Ownership is derived, never trusted from the manifest: changing it can
      // otherwise make a dirty graph masquerade as belonging to a clean unit.
      if (a.owner != e.owner) {
        return refuse("graph owner changed: ", a.name);
      }
    }

    if (!full_clean && clean.empty()) {
      return Graph_restore::miss;  // nothing restorable — leave the destination library untouched
    }
    if (!full_clean) {
      // A stored record with no derivable owner cannot be split between the
      // replayed (clean) half and the live (dirty) half of a partial restore:
      // skipping it silently LOSES the warning (the clean unit's pipeline does
      // not re-run), and the regeneration stored after this run would drop it
      // from every later TOTAL restore too. Keep the counted refusal for that
      // case only; fully attributed generations still take the partial path.
      bool unattributed = false;
      for (const auto& stored : expected->pipeline_diags) {
        if (stored.owner.empty() && stored.diagnostic.category != "progress") {  // the totals of a run are not replayed
          unattributed = true;
          break;
        }
      }
      if (unattributed) {
        for (const auto& row : expected->rows) {
          if (row.has_body && row.design && !row.owner.empty() && clean.contains(row.owner) && !row.unit_key.empty()
              && row.unit_key == key_of(row.owner, res)) {
            res.compile_cache_overlay_graphs.push_back(row.name);
          }
        }
        return refuse("stored diagnostic has no source owner");
      }
    }
    // Units that run live instead of being restored.
    std::set<std::string> run_live;
    const bool explain = livehd::diag::enabled("compile.cache");
    const auto go_live = [&](const std::string& owner, std::string_view reason, std::string_view cause) {
      const bool added = run_live.insert(owner).second;
      if (added && explain) {
        livehd::diag::info("compile.cache", "unit-runs-live", "io").msg("unit `{}` is lowered again: {} `{}`", owner, reason, cause).emit();
      }
      return added;
    };
    if (!full_clean && explain) {
      std::string edited;
      for (const auto& [unit, key] : res.compile_cache_unit_keys) {
        if (!clean.contains(unit)) {
          absl::StrAppend(&edited, edited.empty() ? "`" : ", `", unit, "`");
        }
      }
      livehd::diag::info("compile.cache", "units-edited", "io").msg("lowered again for the edit: {}", edited).emit();
    }
    // Only this design's modules: a generation stored from a shared lg: dir
    // also snapshots other designs' modules, and restoring one would revert
    // whatever its design rebuilt there since (a cold compile never touches it).
    auto owner_eligible = [&](const Graph_row& row) {
      return row.design
             && (full_clean
                 || (!row.owner.empty() && clean.contains(row.owner) && !run_live.contains(row.owner) && !row.unit_key.empty()
                     && row.unit_key == key_of(row.owner, res)));
    };
    // pass.legalize INLINES a child instance into its parent body (the stored
    // row's `inlined` list), copying the child body as it stands when the
    // PARENT's legalize runs. In a cold compile that is the child right after
    // tolg + the first cprop/bitwidth; a restored child is its FINAL post-
    // formal body, which the later passes have already reshaped. So a live
    // parent that inlined a restored child came out structurally different
    // from the cold compile (equivalent, but H5's warm==cold gate failed: dino
    // bug1 rebuilt its top with other Sum/And operand orders and fewer
    // sext/get_mask cells). A child a LIVE parent inlined therefore runs live
    // too, so the parent inlines exactly what a cold compile inlines. The
    // child's content is unchanged, so this does not dirty its OTHER callers:
    // their stored bodies (with the same inlined copy) stay restorable.
    const auto pull_inlined_children_live = [&] {
      for (bool grew = true; grew;) {
        grew = false;
        for (const auto& row : expected->rows) {
          if (row.inlined.empty() || !row.has_body || !row.design || owner_eligible(row)) {
            continue;  // a restored parent keeps its stored inlined copies
          }
          for (const auto& callee : row.inlined) {
            const auto owner = owner_of(callee, res);
            if (!owner.empty() && clean.contains(owner) && go_live(owner, "inlined by the live module", row.name)) {
              grew = true;
            }
          }
        }
      }
    };
    // The units a unit lowered again can call: its imports, and what those import.
    const absl::flat_hash_map<std::string, std::vector<std::string>> imports_of(res.compile_cache_imports.begin(), res.compile_cache_imports.end());
    const auto reached_by_live = [&] {
      std::vector<std::string> pending(run_live.begin(), run_live.end());
      for (const auto& unit : res.compile_cache_unit_keys) {
        if (!clean.contains(unit.first)) {
          pending.push_back(unit.first);
        }
      }
      std::set<std::string> reached;
      while (!pending.empty()) {
        const auto from = std::move(pending.back());
        pending.pop_back();
        if (const auto it = imports_of.find(from); it != imports_of.end()) {
          for (const auto& to : it->second) {
            if (reached.insert(to).second) {
              pending.push_back(to);
            }
          }
        }
      }
      return reached;
    };
    // A default-top specialization (minter "", see pass_upass) REPLACED its
    // generic template in the stored forest, so a live caller would find no
    // template to mint a new binding from. Without one the unit stays whole.
    const auto pull_replaced_templates_live = [&] {
      for (bool grew = true; grew;) {
        grew = false;
        const auto reached = reached_by_live();
        for (const auto& mint : expected->mints) {
          const auto& name = expected->lnast_order[mint.index];
          const auto owner = owner_of(name, res);
          if (std::ranges::contains(mint.minters, "") && reached.contains(owner) && go_live(owner, "its default specialization replaced the template", name)) {
            grew = true;
          }
        }
      }
    };
    std::set<std::string> restored_owners;
    auto owner_graph_restored = [&](std::string_view name) {
      const auto owner = owner_of(name, res);
      return clean.contains(owner) && restored_owners.contains(owner);
    };

    // Replace clean post-parse file trees with their cached post-upass file and
    // derived-lambda trees. They remain visible to constprop/inlining for dirty
    // callers, while upass/tolg skip rebuilding them. Decoded BEFORE the
    // destination library is touched, so a tree that fails to decode refuses a
    // restore that has not mutated anything yet.
    //
    // INDEX-aligned with lnast_order, never name-keyed: the store writes one
    // lowered_ln/unit_<i> per ENTRY, and lnast_order legally repeats a name. A
    // generic module called with every generic at its declaration default
    // yields TWO trees under one name -- the template and its IDENTITY
    // specialization (pass_upass deliberately keeps both). A name-keyed
    // single-slot map dropped the second tree and refused the WHOLE restore at
    // that name's second occurrence: on a Verilog-derived design full of
    // defaulted parameters (minion: 61 such pairs) no one-module edit could
    // ever reuse a graph.
    // The owners that must run live for the hidden valid ports
    // (see the loop below). `cached` holds the restored trees; every other
    // entry is re-lowered: its prior metadata stands for it with its body
    // unknown (havoc), and one placeholder per live owner stands for the units
    // it may add, calling anything it imports.
    std::string vp_top;
    bool vp_top_lost = false;  // a named top the prior generation did not hold
    if (!top.empty() && top != "-auto-top") {
      vp_top = resolve_top_name(expected->lnast_order, top, /*diag_pass=*/"");
      vp_top_lost = vp_top.empty();
    }
    // The prior metadata tree of each re-lowered entry, loaded once for every
    // round of the loop below (nullptr: none on disk).
    std::vector<std::shared_ptr<Lnast>> vp_prior(expected->lnast_order.size());
    std::vector<uint8_t> vp_prior_tried(expected->lnast_order.size(), 0);
    const auto valid_port_live_owners = [&](const std::vector<std::shared_ptr<Lnast>>& restored, const std::set<std::string>& live_owners) {
      std::vector<uPass_tolg::Valid_port_bound> bound;
      std::vector<std::string> owner_at;
      std::set<std::string> live;  // the owners re-lowered now
      for (size_t i = 0; i < expected->lnast_order.size(); ++i) {
        const auto& name = expected->lnast_order[i];
        auto owner = owner_of(name, res);
        if (restored[i]) {
          bound.push_back(uPass_tolg::Valid_port_bound{.ln = restored[i]});
        } else {
          if (!vp_prior_tried[i]) {
            vp_prior_tried[i] = 1;
            try {
              vp_prior[i] = load_compact_lnast(res.compile_cache_scope + "/lg/lowered_ln/" + lowered_lnast_dir(i), name);
            } catch (...) {
              vp_prior[i] = nullptr;
            }
          }
          std::shared_ptr<Lnast> old = vp_prior[i];
          if (!old) {
            return std::vector<std::string>{};  // no prior metadata: the stale-instance check stays the guard
          }
          bound.push_back(uPass_tolg::Valid_port_bound{.ln = std::move(old), .havoc = true});
          live.insert(owner);
        }
        owner_at.push_back(std::move(owner));
      }
      for (const auto& o : live_owners) {
        live.insert(o);
      }
      for (const auto& unit : res.compile_cache_unit_keys) {
        if (!clean.contains(unit.first)) {
          live.insert(unit.first);
        }
      }
      if (live.empty()) {
        return std::vector<std::string>{};
      }
      if (vp_top_lost) {
        return std::vector<std::string>(owner_at.begin(), owner_at.end());  // nothing to bound against
      }
      // Whether an owner's new body may mint a nil: its current trees (when the
      // compile holds them) or its prior facts; an owner none of whose trees
      // is here counts as minting one. One pass over the trees and one over the
      // units (not one of each per owner).
      std::map<std::string, std::pair<bool, bool>> owner_nil;  // live owner -> (seen, nil)
      for (const auto& o : live) {
        owner_nil.emplace(o, std::pair<bool, bool>{false, false});
      }
      for (const auto& ln : var.lnasts) {
        if (!ln) {
          continue;
        }
        const auto it = owner_nil.find(owner_of(ln->get_top_module_name(), res));
        if (it == owner_nil.end()) {
          continue;
        }
        it->second.first = true;
        it->second.second = it->second.second || uPass_tolg::may_mint_nil(*ln);
      }
      for (size_t i = 0; i < bound.size(); ++i) {
        const auto it = owner_nil.find(owner_at[i]);
        if (it != owner_nil.end() && !it->second.second) {
          const auto facts = bound[i].ln->tolg_valid_summary().value_or(std::string{});
          it->second.second = facts.find("\tN") != std::string::npos || facts.find("\tS:N") != std::string::npos;  // (a stage's own)
        }
      }
      std::map<std::string, bool> may_nil;
      for (const auto& [o, seen_nil] : owner_nil) {
        may_nil[o] = seen_nil.second || !seen_nil.first;
      }
      const size_t real = bound.size();
      std::map<std::string, size_t> placeholder_at;
      for (const auto& o : live) {
        placeholder_at.emplace(o, real + placeholder_at.size());
      }
      std::map<std::string, std::vector<size_t>> units_of_owner;  // owner -> its unit indices, ascending
      for (size_t i = 0; i < real; ++i) {
        units_of_owner[owner_at[i]].push_back(i);
      }
      for (const auto& o : live) {
        std::set<std::string> reach{o};
        if (const auto it = imports_of.find(o); it != imports_of.end()) {
          reach.insert(it->second.begin(), it->second.end());
        }
        bool nil = may_nil[o];
        for (const auto& r : reach) {
          if (const auto it = may_nil.find(r); it != may_nil.end()) {
            nil = nil || it->second;  // an inlined edit carries its nil along
          }
        }
        uPass_tolg::Valid_port_bound placeholder{.havoc = true, .havoc_nil = nil};
        for (const auto& r : reach) {
          if (const auto it = units_of_owner.find(r); it != units_of_owner.end()) {
            placeholder.may_call.insert(placeholder.may_call.end(), it->second.begin(), it->second.end());
          }
        }
        std::ranges::sort(placeholder.may_call);  // unit order
        if (const auto it = units_of_owner.find(o); it != units_of_owner.end()) {
          for (const auto i : it->second) {
            if (bound[i].havoc) {
              bound[i].havoc_nil = nil;
              bound[i].may_call.push_back(placeholder_at.at(o));  // what it may add is reached through it
            }
          }
        }
        bound.push_back(std::move(placeholder));
      }
      std::vector<std::string> out;
      for (const auto i : uPass_tolg::valid_port_unstable(bound, vp_top)) {
        if (i < real && !bound[i].havoc) {
          out.push_back(owner_at[i]);
        }
      }
      return out;
    };
    // A constant-specialized graph is the final, folded version of a
    // particular caller's bindings. Feeding it back into specialization
    // alongside a fresh caller can change operand order and native objects
    // even when the valid ports agree. In that case keep the conservative
    // closure. Check provenance, never generated-looking name suffixes.
    const bool check_after_upass = !full_clean && retain_lnasts && deferred && std::ranges::none_of(actual, [&](const auto& row) {
      return row.has_body && cache.find_io(row.name)->get_graph()->get_input_node().attr(livehd::attrs::specialization_origin).has();
    });
    std::vector<std::shared_ptr<Lnast>> cached(expected->lnast_order.size());
    auto decoded = cached;                                     // every tree that a round read
    std::vector<std::pair<size_t, std::string>> kept_minters;  // the callers of the last round that still mint a tree
    // Graph names of runner-minted trees no kept call site mints any more.
    std::set<std::string> unminted;
    std::vector<std::string> pending_mints;
    // The modules with a body that each module of the generation instantiates.
    absl::flat_hash_map<std::string, std::vector<std::string>> uses;
    const auto used_by = [&](const std::string& name) -> const std::vector<std::string>& {
      const auto [at, fresh] = uses.try_emplace(name);
      if (fresh) {
        std::set<std::string> children;
        for (const auto node : cache.find_io(name)->get_graph()->body().nodes()) {
          if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub) {
            if (const auto child = node.get_subnode_io(); child && child->has_graph()) {
              children.emplace(child->get_name());
            }
          }
        }
        at->second.assign(children.begin(), children.end());
      }
      return at->second;
    };
    for (;;) {
      if (!full_clean) {
        pull_replaced_templates_live();  // run_live only grows, here and below
        pull_inlined_children_live();
      }
      restored_owners.clear();
      for (const auto& row : expected->rows) {
        if (row.has_body && owner_eligible(row) && !row.owner.empty()) {
          restored_owners.emplace(row.owner);
        }
      }
      if (full_clean) {
        break;
      }
      std::fill(cached.begin(), cached.end(), nullptr);
      unminted.clear();
      pending_mints.clear();
      kept_minters.clear();
      for (size_t i = 0; i < expected->lnast_order.size(); ++i) {
        const auto& name = expected->lnast_order[i];
        if (owner_graph_restored(name)) {
          if (!decoded[i]) {
            decoded[i] = load_compact_lnast(res.compile_cache_scope + "/lg/lowered_ln/" + lowered_lnast_dir(i), name);
          }
          cached[i] = decoded[i];
        }
      }
      // Specialization can retire a concrete unit's original GraphIO when
      // every old caller used a constant-bound copy. Marking its source tree
      // graph-restored would skip register_io for the original definition,
      // including comb callees instantiated by a newly live caller. Rebuild just such
      // owners from their source trees; unrelated final graphs remain reusable.
      bool missing_concrete_body = false;
      const auto reached = reached_by_live();
      for (const auto& ln : cached) {
        if (!ln || ln->is_template()) {
          continue;
        }
        const auto kind = ln->get_lambda_kind();
        if (!ln->is_test() && (kind == "mod" || kind == "pipe" || kind == "comb") && !cache.find_io(std::string(ln->get_graph_name()))) {
          const auto owner = owner_of(ln->get_top_module_name(), res);
          if (reached.contains(owner) && go_live(owner, "every old caller used a specialized copy of", ln->get_top_module_name())) {
            missing_concrete_body = true;
          }
        }
      }
      if (missing_concrete_body) {
        continue;  // recompute the restored-owner closure before decoding again
      }
      // A specialization (or lifted loop body) belongs to its CALL SITES, not
      // to the unit that owns its name: a clean generic unit's `sib<W=4>` was
      // minted by a caller that may be dirty now and bind `sib<W=5>`. Keep a
      // restored minted tree only while a kept, non-template restored tree
      // minted it (to a fixpoint: a specialization can mint another). A dirty
      // minter does not count -- its upass re-mints whatever it still calls,
      // and restoring the old one would emit a ghost module no call site uses.
      std::vector<const Stored_mint*> mint_at(expected->lnast_order.size(), nullptr);
      for (const auto& mint : expected->mints) {
        mint_at[mint.index] = &mint;
      }
      // Trees whose call sites stay in effect. "" stands for the design itself,
      // which mints its generic top at the declaration defaults.
      std::set<std::string> kept{""};
      for (size_t i = 0; i < cached.size(); ++i) {
        if (cached[i] && mint_at[i] == nullptr && !cached[i]->is_template()) {
          kept.insert(expected->lnast_order[i]);
        }
      }
      std::vector<bool> live(cached.size(), false);
      const auto keep_descendants = [&] {
        for (bool changed = true; changed;) {
          changed = false;
          for (size_t i = 0; i < cached.size(); ++i) {
            if (!cached[i] || mint_at[i] == nullptr || live[i]) {
              continue;
            }
            const auto& minters = mint_at[i]->minters;
            if (std::any_of(minters.begin(), minters.end(), [&kept](const auto& m) { return kept.contains(m); })) {
              live[i] = true;
              changed = true;
              if (!cached[i]->is_template()) {
                kept.insert(expected->lnast_order[i]);
              }
            }
          }
        }
      };
      keep_descendants();
      // An identity specialization at its declaration defaults has the
      // template's name and depends only on that unchanged template. Keep it
      // provisionally for simulation: a live caller must actually request it
      // again in pass.upass before we can publish or lower the mixed design.
      // Do not carry forward any of the old live callers as evidence.
      if (check_after_upass) {
        std::set<std::string> templates;
        for (const auto& ln : cached) {
          if (ln && ln->is_template()) {
            templates.emplace(ln->get_top_module_name());
          }
        }
        for (size_t i = 0; i < cached.size(); ++i) {
          if (!cached[i] || live[i] || !mint_at[i] || cached[i]->is_template() || cached[i]->get_lambda_kind() != "mod"
              || !templates.contains(expected->lnast_order[i]) || std::ranges::all_of(mint_at[i]->minters, owner_graph_restored)) {
            continue;
          }
          live[i] = true;
          pending_mints.push_back(expected->lnast_order[i]);
          kept.insert(expected->lnast_order[i]);
        }
        keep_descendants();
      }
      for (size_t i = 0; i < cached.size(); ++i) {
        if (!cached[i] || mint_at[i] == nullptr) {
          continue;
        }
        if (!live[i]) {
          cached[i].reset();
          unminted.insert(expected->lnast_order[i]);
          continue;
        }
        for (const auto& minter : mint_at[i]->minters) {
          if (kept.contains(minter)) {
            kept_minters.emplace_back(i, minter);  // a dirty minter re-records itself if it still mints it
          }
        }
      }
      // A stored pipeline record is replayed per restored UNIT, so an unminted
      // tree's warnings would come back with its unit's other trees (and ride
      // every later generation) although nothing emits them any more: such a
      // unit runs live instead, re-emitting exactly what its trees still say.
      std::set<std::string> stale_records;
      for (const auto& name : unminted) {
        const auto owner = owner_of(name, res);
        if (std::any_of(expected->pipeline_diags.begin(), expected->pipeline_diags.end(),
                        [&owner](const Stored_diag& stored) { return stored.owner == owner; })) {
          stale_records.insert(owner);
          go_live(owner, "stored messages of a specialization without a caller", name);
        }
      }
      // A restored body was built with the hidden valid ports (and
      // the output commit placement) its generation solved, and they depend on
      // the units around it. Bound them with every live unit's new body unknown
      // (uPass_tolg::valid_port_unstable); a restored unit whose ports may move,
      // and every restored caller binding them, runs live too.
      // Simulation holds the captured sources through the exact port solve
      // before GraphIO registration. Speculate only there: the bounds treat
      // every input of an edited caller as flowing to every sibling, even
      // when the edit only changes arithmetic on an unrelated output.
      if (!check_after_upass) {
        for (auto& owner : valid_port_live_owners(cached, run_live)) {
          if (clean.contains(owner) && !run_live.contains(owner)) {
            go_live(owner, "its hidden valid ports may move", owner);
            stale_records.insert(std::move(owner));
          }
        }
      }
      // A copy of a module for the constants of its callers (pass.specialize) has no tree of its own. When it uses a module that
      // is not restored, its callers run live and derive it again. A module with a tree has to run live itself.
      if (stale_records.empty()) {
        std::set<std::string> restored, trees;
        for (size_t i = 0; i < actual.size(); ++i) {
          if (actual[i].has_body && owner_eligible(expected->rows[i]) && !unminted.contains(actual[i].name)) {
            restored.insert(actual[i].name);
          }
        }
        for (const auto& ln : cached) {
          if (ln && !ln->is_template()) {
            trees.emplace(ln->get_graph_name());
          }
        }
        for (bool changed = true; changed;) {
          changed = false;
          for (auto it = restored.begin(); it != restored.end();) {
            const auto& children = used_by(*it);
            const auto missing = std::ranges::find_if(children, [&](const auto& child) { return !restored.contains(child); });
            if (missing == children.end()) {
              ++it;
              continue;
            }
            const auto owner = owner_of(*it, res);
            if (trees.contains(*it) || std::ranges::contains(expected->pipeline_diags, owner, &Stored_diag::owner)) {
              go_live(owner, "it uses the module", *missing);
              stale_records.insert(owner);
            }
            unminted.insert(*it);
            it = restored.erase(it);
            changed = true;
          }
        }
      }
      if (stale_records.empty()) {
        break;
      }
    }
    for (const auto& [i, minter] : kept_minters) {
      cached[i]->add_minter(minter);
    }
    auto eligible = [&](const Graph_row& row) { return owner_eligible(row) && !unminted.contains(row.name); };

    // Restored names are committed to `res` only when this function completes:
    // graph_pipeline_and_emits excludes those names from the recipe passes, the
    // latch-contract check, and pass.formal, so a half-restored list surviving
    // a failure would exempt the freshly re-lowered fallback graphs from all
    // three — and the store would then cache the unoptimized result.
    std::vector<std::string> restored_names;
    std::set<std::string> eligible_names;
    for (size_t i = 0; i < actual.size(); ++i) {
      const auto& row = actual[i];
      if (row.has_body && eligible(expected->rows[i])) {
        eligible_names.insert(row.name);
        restored_names.push_back(row.name);
      }
    }

    std::shared_ptr<uPass_detuple_registry> layouts;
    if (!full_clean && !eligible_names.empty()) {
      layouts = load_type_layouts(fs::path(res.compile_cache_scope) / "lg/lowered_ln/type_layouts.bin", restored_owners);
    }

    // Never mix a final caller with a retired specialization of a live
    // owner. Its callee can acquire different port ids during live lowering.
    for (const auto& name : eligible_names) {
      for (const auto& child : used_by(name)) {
        if (!eligible_names.contains(child)) {
          return refuse("restored graph depends on a live definition: ", child);
        }
      }
    }

    // The restore replaces exactly the modules it restores. Everything else in
    // the destination stays as a cold compile would find it: a dirty module
    // keeps its current declarations, so tolg's stale-instance guard compares
    // its new interface against the one every instance in the library was
    // built with (deleting it here made tolg see a FRESH GraphIO and skip the
    // guard, silently rewiring another scope's instance); and a leftover of a
    // unit that left the closure stays for compile_cache_prune_graphs, which
    // never deletes a module something else in the library still instantiates.
    auto& dst = livehd::Hhds_graph_library::instance(lib_path);
    std::set<std::string> held;  // what the destination held before the merge
    for (const auto gid : dst.all_io_gids()) {
      if (auto io = dst.find_io(gid)) {
        held.emplace(io->get_name());
      }
    }
    // A restored module whose declarations differ from the ones the destination
    // holds (another compile rebuilt it, or the scope's last generation went to
    // a different library) would silently rebind every instance of it there.
    // Refuse before touching anything: the full lowering runs the guard.
    for (const auto& name : eligible_names) {
      const auto dio = held.contains(name) ? dst.find_io(name) : nullptr;
      const auto cio = cache.find_io(name);
      if (dio && cio && !same_declarations(*dio, *cio)) {
        return refuse("destination declarations differ: ", name);
      }
    }
    for (const auto& name : eligible_names) {
      if (held.contains(name)) {
        dst.delete_graphio(name);
      }
    }
    materialize_kept_bodies(dst, actual, held, eligible_names);
    // Merge performs the cross-library Sub-Gid remap that a definition-local
    // copy cannot: collision-probed name Gids can differ between the cached
    // and fresh libraries. Bodies the destination already holds are keep-ours;
    // bodyless declarations remain available to restored definitions. A cached
    // body the restore does not take and the destination did not hold only
    // came in with the merge: drop it again (lowering recreates what is live).
    dst.load_merge(res.compile_cache_scope + "/lg");
    for (const auto& row : actual) {
      if (row.has_body && !eligible_names.contains(row.name) && !held.contains(row.name)) {
        dst.delete_graphio(row.name);
      }
    }
    const size_t restored_bodies = eligible_names.size();
    // Scoped load: a cold compile's var holds only this closure's graphs, so
    // foreign modules living in a shared destination library must not leak
    // into var (they would ride every emit). They stay in the library itself.
    //
    // COLLECTED here, COMMITTED to `var` only once nothing below can refuse. A
    // refusal sends the caller into a full lower_lnasts, where tolg deletes every
    // same-named restored body before recreating it (uPass_tolg::run), and
    // Eprp_var::add dedups by shared_ptr identity -- so a handle added before the
    // refusal stayed in var.graphs as a tombstone beside its fresh twin, and the
    // first walk over var.graphs (compile_cache_prune_graphs) read released
    // storage: SIGBUS in opt, "graph is no longer valid" in dbg.
    std::vector<std::shared_ptr<hhds::Graph>> restored_graphs;
    for (const auto& name : eligible_names) {
      auto io = dst.find_io(name);
      if (!io || !io->has_graph()) {
        return refuse("restored body is missing: ", name);  // `var` is still untouched: the caller's full re-lower is safe
      }
      restored_graphs.push_back(io->get_graph());
    }

    if (!full_clean && restored_bodies != 0) {
      // The cold order is handed to pass.upass, which can restore it after
      // dirty lambda bodies have been extracted (those bodies do not exist yet
      // here).
      //
      // Name -> queue, not name -> tree: duplicate top-module names legally
      // coexist (non-imported collisions are tolerated upstream), and a plain
      // map would silently DROP every tree after the first per name while also
      // flipping cold's last-wins registry to first-wins.
      if (deferred) {
        std::set<std::string> replaced;
        for (const auto& name : expected->lnast_order) {
          if (owner_graph_restored(name)) {
            replaced.insert(name);
          }
        }
        materialize_sources(res, var, *deferred, replaced);
      }
      std::map<std::string, std::deque<std::shared_ptr<Lnast>>> current;
      for (auto& ln : var.lnasts) {
        current[std::string(ln->get_top_module_name())].push_back(ln);
      }
      auto take_current = [&](const std::string& name) -> std::shared_ptr<Lnast> {
        auto it = current.find(name);
        if (it == current.end() || it->second.empty()) {
          return {};
        }
        auto ln = std::move(it->second.front());
        it->second.pop_front();
        if (it->second.empty()) {
          current.erase(it);
        }
        return ln;
      };
      std::vector<std::shared_ptr<Lnast>> ordered;
      ordered.reserve(expected->lnast_order.size() + var.lnasts.size());
      for (size_t i = 0; i < expected->lnast_order.size(); ++i) {
        const auto& name = expected->lnast_order[i];
        if (owner_graph_restored(name)) {
          if (auto& cached_ln = cached[i]) {
            cached_ln->set_upass_converged(true);
            cached_ln->set_graph_restored(true);
            ordered.push_back(std::move(cached_ln));
          }
          // else: an unminted specialization, re-minted by upass if still called
          (void)take_current(name);
        } else if (auto ln = take_current(name)) {
          // A dirty file-level root occupies its former cold position. Cached
          // derived trees of that owner are skipped and re-extracted by upass.
          ordered.push_back(std::move(ln));
        }
      }
      // New roots have no cached position. Their original parse order is the
      // deterministic tie-break after the prior generation's units.
      for (const auto& ln : var.lnasts) {
        if (auto rest = take_current(std::string(ln->get_top_module_name()))) {
          ordered.push_back(std::move(rest));
        }
      }
      var.pyrope_type_layouts = std::move(layouts);
      var.lnasts = std::move(ordered);
      var.lnast_order_hint = expected->lnast_order;
    }
    // Past the last refusal: the restored graphs, their hit count and their
    // names become visible to the caller together or not at all.
    for (const auto& g : restored_graphs) {
      var.add(g);
    }
    res.compile_cache.hits += restored_bodies;
    res.compile_cache_restored_graphs = std::move(restored_names);

    const auto design_body = [](const Graph_row& row) { return row.has_body && row.design; };
    const size_t total_bodies = std::count_if(expected->rows.begin(), expected->rows.end(), design_body);
    const bool total = full_clean && restored_bodies == total_bodies && restored_bodies != 0;
    if (total) {
      if (retain_lnasts) {
        var.lnasts = std::move(restored_forest);
      }
      // Total restore: pass.formal is handed no graph, so replaying the stored
      // set reproduces the cold diagnostics exactly. A partial restore was
      // already refused above when the generation carries any.
      replay_pipeline_diags(*expected);
      return Graph_restore::complete;
    }
    if (restored_bodies != 0) {
      // A warning is not a reuse barrier. The stored owner is derived from its
      // source span (or an exact structured graph attribute), so replay only
      // records belonging to restored units; the live pipeline emits the other
      // half (a clean unit that is not restored runs live too). Unattributed
      // records deliberately stay live-only.
      replay_pipeline_diags(*expected, &restored_owners);
      res.compile_cache_pending_mints = std::move(pending_mints);
      return Graph_restore::partial;
    }
    return Graph_restore::miss;
  } catch (const Lhd_error& error) {
    return refuse(error.msg);
  } catch (const std::exception& error) {
    return refuse(error.what());
  } catch (...) {
    return refuse("could not read the graph generation");
  }
}

Overlay_status compile_cache_overlay_clean_graphs(Result& res, Eprp_var& var, const std::string& lib_path) {
  if (res.compile_cache_overlay_graphs.empty()) {
    return Overlay_status::ok;
  }
  Phase_timer phase(res, "compile.cache.lg_overlay");
  // Everything before `mutated` turns true is VALIDATION of the cache scope.
  // The destination library still holds the complete live-derived design there,
  // so a refusal costs exactness, not correctness -- it is COUNTED and the
  // caller warns. From the first delete_graphio on, the destination is
  // mid-transplant and a failure is real damage.
  bool mutated = false;
  const auto decline = [&res]() {
    ++res.compile_cache.refused;
    // Consume the pending list either way: no counter or report may later claim
    // these bodies were reused when none were transplanted.
    res.compile_cache_overlay_graphs.clear();
    return Overlay_status::declined;
  };
  try {
    auto expected = read_graph_inventory(res);
    if (!expected || expected->whole_design_only) {
      return decline();
    }
    check_ir_body_magic(res.compile_cache_scope + "/lg", "graph_", kHhdsGraphBodyMagic, "compile cache lg:");
    auto& cache = livehd::Hhds_graph_library::instance(res.compile_cache_scope + "/lg");
    bool digestable = true;
    auto actual = graph_rows(cache, res, digestable);
    if (!digestable || actual.size() != expected->rows.size()) {
      return decline();
    }
    for (size_t i = 0; i < actual.size(); ++i) {
      const auto& a = actual[i];
      const auto& e = expected->rows[i];
      if (a.name != e.name || a.interface_hash != e.interface_hash || a.has_body != e.has_body || a.h0 != e.h0 || a.h1 != e.h1 || a.inlined != e.inlined
          || a.owner != e.owner) {
        return decline();
      }
    }

    auto& dst_pre = livehd::Hhds_graph_library::instance(lib_path);
    std::set<std::string> wanted(res.compile_cache_overlay_graphs.begin(), res.compile_cache_overlay_graphs.end());
    // A cached body carries the `proven` / `runtime_check` that pass.formal
    // stamped in the invocation that STORED it, and those are properties of the
    // WHOLE design, not of this unit: pass.formal's budget is a total wall clock
    // (default 10 s) that runs out partway through a large core, so which
    // obligations get an answer moves when any sibling changes. This run's live
    // body already carries the annotations for THIS design, so transplanting the
    // cached one would replace a fresh, correct annotation with a stale one --
    // and in the dangerous direction a stale `proven` makes cgen elide a runtime
    // check the edited design no longer proves. Overlay is exactness, not
    // correctness, so a unit whose annotations disagree simply keeps its live
    // body (the same downgrade `decline()` takes wholesale).
    {
      const auto formal_attrs = [](const hhds::Graph* g) {
        std::vector<std::tuple<uint64_t, uint32_t, uint32_t>> v;
        for (auto node : g->body().nodes(hhds::Node_order::forward)) {
          const bool p = livehd::graph_util::has_proven(node);
          const bool r = livehd::graph_util::has_runtime_check(node);
          if (!p && !r) {
            continue;  // the overwhelming majority -- only annotated nodes matter
          }
          v.emplace_back(static_cast<uint64_t>(node.get_debug_nid()), p ? livehd::graph_util::proven_of(node) : ~uint32_t{0},
                         r ? livehd::graph_util::runtime_check_of(node) : ~uint32_t{0});
        }
        std::sort(v.begin(), v.end());
        return v;
      };
      std::vector<std::string> stale;
      for (const auto& name : wanted) {
        auto cio = cache.find_io(name);
        auto lio = dst_pre.find_io(name);
        if (!cio || !lio || !cio->has_graph() || !lio->has_graph()) {
          continue;  // the row check above already proved the shapes agree
        }
        if (formal_attrs(cio->get_graph().get()) != formal_attrs(lio->get_graph().get())) {
          stale.push_back(name);
        }
      }
      for (const auto& name : stale) {
        wanted.erase(name);
        std::erase(res.compile_cache_overlay_graphs, name);
        ++res.compile_cache.refused;
      }
      if (wanted.empty()) {
        res.compile_cache_overlay_graphs.clear();
        return Overlay_status::ok;  // nothing left to transplant; live result stands
      }
    }
    std::vector<std::string> var_names;
    var_names.reserve(var.graphs.size());
    for (const auto& graph : var.graphs) {
      var_names.emplace_back(graph ? std::string(graph->get_name()) : std::string{});
    }
    auto& dst = dst_pre;
    std::set<std::string> held;  // what the destination held before the merge
    for (const auto gid : dst.all_io_gids()) {
      if (auto io = dst.find_io(gid)) {
        held.emplace(io->get_name());
      }
    }
    materialize_kept_bodies(dst, actual, held, wanted);
    mutated = true;  // past this point a failure is not cosmetic
    for (const auto& name : wanted) {
      dst.delete_graphio(name);
    }
    // load_merge remaps every cached Sub Gid through the destination's actual
    // name table. Non-overlay bodies already present in dst are keep-ours; a
    // cached body the live result pruned (or never had) only came in with the
    // merge and must not come back as a ghost.
    dst.load_merge(res.compile_cache_scope + "/lg");
    for (const auto& row : actual) {
      if (row.has_body && !wanted.contains(row.name) && !held.contains(row.name)) {
        dst.delete_graphio(row.name);
      }
    }
    // load_merge replaces each selected Graph object after its stable name is
    // reintroduced. Refresh Eprp_var's shared_ptrs before emit/store; retaining
    // the deleted fresh objects would make downstream traversal assert even
    // though Sub Gids in dirty parents already resolve to the merged bodies.
    for (size_t i = 0; i < var.graphs.size(); ++i) {
      if (!wanted.contains(var_names[i])) {
        continue;
      }
      auto io = dst.find_io(var_names[i]);
      if (!io || !io->has_graph()) {
        // Not a benign race: the row check above proved this name has a body in
        // the cache, and its fresh body is already deleted here. The library is
        // missing a module this compile produced -- damage, not a downgrade.
        ++res.compile_cache.refused;
        return Overlay_status::damaged;
      }
      var.graphs[i] = io->get_graph();
    }
    res.compile_cache_overlay_graphs.clear();
    return Overlay_status::ok;
  } catch (...) {
    if (mutated) {
      // load_merge/delete_graphio threw with the destination half-transplanted.
      ++res.compile_cache.refused;
      return Overlay_status::damaged;
    }
    // A corrupt cached body magic, an unreadable inventory, a racing scope: the
    // destination was never touched, so the live result stands.
    return decline();
  }
}

void compile_cache_prune_graphs(const Eprp_var& var, const Result& res, const std::string& lib_path) {
  auto& lib = livehd::Hhds_graph_library::instance(lib_path);
  std::set<std::string> produced;  // this compile's graphs
  std::set<std::string> live;      // ... and whatever they instantiate
  for (const auto& graph : var.graphs) {
    if (!graph) {
      continue;
    }
    produced.emplace(graph->get_name());
    live.emplace(graph->get_name());
    for (const auto node : graph->body().nodes()) {
      if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub) {
        if (auto child = node.get_subnode_io()) {
          live.emplace(child->get_name());
        }
      }
    }
  }
  // Pruning is MANIFEST-scoped: this compile may only delete artifacts of its
  // own units — the current closure plus units of this same scope's PREVIOUS
  // generation (an import edit legitimately drops a unit from the closure, and
  // its modules are then ghosts) and the modules the library's ownership record
  // lists (lg_owners_load). A shared emit lg: dir also accumulates modules that
  // OTHER compiles' units own; those are someone else's live closure and
  // deleting them would corrupt every later consumer that links against the
  // library.
  std::set<std::string, std::less<>> owners;
  for (const auto& [unit, key] : res.compile_cache_unit_keys) {
    owners.emplace(unit);
  }
  for (const auto& unit : res.compile_cache_prior_units) {
    owners.emplace(unit);
  }
  for (const auto& ln : var.lnasts) {  // covers cache-disabled compiles too
    if (ln) {
      owners.emplace(ln->get_top_module_name());
    }
  }
  const auto owned = [&owners](std::string_view name) {  // name_within_unit of any owner
    for (;;) {
      if (owners.contains(name)) {
        return true;
      }
      const auto dot = name.rfind('.');
      if (dot == std::string_view::npos) {
        return false;
      }
      name = name.substr(0, dot);
    }
  };
  // Another design's root is never ours to delete, even when one of our units'
  // names covers it (a shared unit); what it instantiates stays through the
  // reference walk below.
  const std::set<std::string> claimed(res.lg_foreign_claims.begin(), res.lg_foreign_claims.end());
  std::set<std::string> stale;
  for (const auto gid : lib.all_io_gids()) {
    if (auto io = lib.find_io(gid); io) {
      std::string name(io->get_name());
      if (!live.contains(name) && owned(name) && !claimed.contains(name)) {
        stale.insert(std::move(name));
      }
    }
  }
  // Reference-aware over the WHOLE library, not just this compile's graphs: a
  // leftover some surviving module still instantiates (another scope's caller
  // in a shared dir) stays, and so does everything it instantiates in turn.
  // Deleting it left that caller silently without its instance. A kept
  // leftover that binds a changed interface is refused afterwards
  // (uPass_tolg::check_leftover_instances).
  if (!stale.empty()) {
    std::vector<std::string> keep;
    const auto visit = [&](std::string_view module) {
      auto io = lib.find_io(module);
      if (!io || !io->has_graph()) {
        return;
      }
      for (const auto node : io->get_graph()->body().nodes()) {
        if (livehd::graph_util::type_op_of(node) != Ntype_op::Sub) {
          continue;
        }
        if (auto child = node.get_subnode_io()) {
          if (auto it = stale.find(std::string(child->get_name())); it != stale.end()) {
            keep.push_back(*it);
            stale.erase(it);
          }
        }
      }
    };
    for (const auto gid : lib.all_io_gids()) {
      auto io = lib.find_io(gid);
      if (io && !produced.contains(std::string(io->get_name())) && !stale.contains(std::string(io->get_name()))) {
        visit(io->get_name());  // a surviving module this compile did not produce
      }
    }
    while (!keep.empty()) {
      const auto module = std::move(keep.back());
      keep.pop_back();
      visit(module);
    }
  }
  for (const auto& name : stale) {
    lib.delete_graphio(name);
  }
}

void compile_cache_store_graphs(Options& opts, Result& res, const Eprp_var& var, const std::string& lib_path) {
  if (res.compile_cache_scope.empty() || res.compile_cache_closure_key.empty() || var.graphs.empty()) {
    return;
  }
  // A failing generation must stay cold. A warm restore skips the whole graph
  // pipeline — pass.formal included — so caching a run whose formal stage
  // refuted (or that errored in any way) would flip the rerun to a silent
  // pass instead of reproducing the same verdicts.
  if (livehd::diag::sink().has_errors()) {
    return;
  }
  // Same reproduce-the-verdicts rule for WARNING-level outcomes, but carried
  // rather than refused: a restored graph never re-enters upass/tolg/cprop/
  // pass.formal, so a warm run would otherwise print strictly fewer records
  // than the cold run of the same sources. Refusing to store instead (the old
  // `pass.formal` rule) cost such a design every byte of graph reuse forever —
  // minion's 24 `onehot-deferred` warnings made its whole compile cache
  // parse-only.
  //
  // [diag_mark, diag_end) is EXACTLY the window a warm restore skips, and both
  // ends are load-bearing. Before the mark is the front end (Tier A: re-emitted
  // by whichever unit reparses) plus the deferred-source materialization, which
  // runs warm too. After the end are the EMITS — cgen verilog/sim/pyrope and
  // lg.save — which also run warm, and whose diagnostics depend on the `--emit`
  // slots that `context_descriptor` deliberately leaves out of the cache key:
  // storing them would replay an `inou.cgen.sim` warning onto a later run that
  // asked for no sim emit at all.
  //
  // Every non-error severity rides, not just warnings: an `info` progress
  // record from a pipeline pass (pass.bitfuzz) is skipped by a warm restore in
  // exactly the same way. Errors cannot reach here (has_errors() bailed above);
  // the guard keeps it that way if that ever changes.
  std::vector<Stored_diag> pipeline_diags;
  {
    // The prior inventory is needed only to attribute stored records; loading
    // and re-parsing it on the (common) diagnostic-free store is pure waste.
    std::optional<Prior_cache> current;
    const auto& records = livehd::diag::sink().records();
    const size_t begin = std::min(res.compile_cache_diag_mark, records.size());
    const size_t end = std::min(res.compile_cache_diag_end, records.size());
    for (size_t i = begin; i < end; ++i) {
      const auto& record = records[i];
      if (record.severity != livehd::diag::Severity::error && record.pass != "compile.cache") {
        if (!current) {
          current = load_prior(res.compile_cache_scope, res.compile_cache_context);
        }
        pipeline_diags.push_back(Stored_diag{diagnostic_owner(record, *current, res), record});
      }
    }
  }
  Phase_timer phase(res, "compile.cache.lg_store");
  const auto temp = res.compile_cache_scope + std::format("/lg.new.{}", static_cast<long>(::getpid()));
  try {
    std::error_code ec;
    fs::remove_all(temp, ec);
    auto& src = livehd::Hhds_graph_library::instance(lib_path);
    const bool already_saved = std::any_of(opts.emit_dirs.begin(), opts.emit_dirs.end(), [](const auto& out) { return out.kind == "lg"; });
    if (!already_saved) {
      // An lg: emit has already serialized this exact final library. Other
      // output shapes keep it memory-only, so serialize once before snapshot.
      lg_owners_save(res, var, lib_path);
    }
    bool digestable = true;
    auto rows = graph_rows(src, res, digestable);
    if (!digestable) {
      ++res.compile_cache.refused;
      fs::remove_all(temp, ec);
      return;
    }
    std::set<std::string> held;
    for (const auto& graph : var.graphs) {
      if (graph) {
        held.emplace(graph->get_name());
      }
    }
    for (auto& row : rows) {
      row.design = held.contains(row.name);
    }
    const auto files = artifact_files(lib_path);
    // Snapshot the already-serialized final GraphLibrary. Rebuilding a second
    // in-memory library with copy_from() and serializing it again dominated
    // cold Backend time; a byte copy is exact, independently owned, and keeps
    // a later overwrite of the user's lg: output from mutating the cache.
    copy_tree_files(lib_path, temp);
    const bool whole_design_only = std::any_of(rows.begin(), rows.end(), [](const Graph_row& row) { return row.snapshot_local; });
    if ((!whole_design_only || opts.command == "sim") && !var.lnasts.empty()) {
      const auto lowered_dir = fs::path(temp) / "lowered_ln";
      fs::create_directories(lowered_dir);
      save_type_layouts(lowered_dir / "type_layouts.bin", var.pyrope_type_layouts.get());
      for (size_t i = 0; i < var.lnasts.size(); ++i) {
        // Restored clean graphs skip both upass and tolg, so bulky CONCRETE
        // `mod`/`pipe` statement bodies — always Sub instances, never inlined
        // or comptime-evaluated — are stored metadata-only (their authoritative
        // form is the cached LGraph). A TEMPLATE module is different: a dirty
        // neighbor needs its body to recreate a concrete specialization, so it
        // must remain available to the function registry. A clean `comb` keeps
        // its body for the same reason (inline/comptime calls). This mirrors the
        // ln: import rule in pyrope_parse.
        const auto lk = var.lnasts[i]->get_lambda_kind();
        const bool meta_only = !var.lnasts[i]->is_template() && (lk == "mod" || lk == "pipe");
        save_compact_lnast(var.lnasts[i], lowered_dir / lowered_lnast_dir(i), meta_only);
      }
    }
    write_graph_inventory(temp + "/graph_inventory.json", res, rows, var.lnasts, files, pipeline_diags, whole_design_only);
    replace_dir(temp, res.compile_cache_scope + "/lg");
  } catch (...) {
    std::error_code cleanup_ec;
    fs::remove_all(temp, cleanup_ec);  // do not strand a full library copy in the scope
    ++res.compile_cache.store_failed;
    throw;
  }
}

void lg_owners_load(const Options& opts, Result& res, const std::string& lib_path) {
  res.lg_owner_design = lg_design_id(opts, lib_path);
  res.lg_foreign_claims.clear();
  std::set<std::string> prior(res.compile_cache_prior_units.begin(), res.compile_cache_prior_units.end());
  for (const auto& [design, record] : read_lg_owners(lib_path)) {
    if (design != res.lg_owner_design) {
      res.lg_foreign_claims.insert(res.lg_foreign_claims.end(), record.roots.begin(), record.roots.end());
    }
    // Every recorded module, another design's too, is prunable once no root
    // claims it and nothing surviving instantiates it: a module only another
    // design's record lists that its roots no longer reach is garbage (this
    // compile rebuilt a module they share), and keeping it pinned a leftover
    // that binds a changed interface -- refused on every later compile.
    for (const auto& module : record.modules) {
      if (prior.insert(module).second) {
        res.compile_cache_prior_units.push_back(module);
      }
    }
  }
}

void lg_owners_save(const Result& res, const Eprp_var& var, const std::string& lib_path) {
  if (res.lg_owner_design.empty()) {
    livehd::Hhds_graph_library::save(lib_path);
    return;
  }
  Lg_record held;
  std::set<std::string> instantiated;
  for (const auto& graph : var.graphs) {
    if (!graph) {
      continue;
    }
    held.modules.emplace(graph->get_name());
    for (const auto node : graph->body().nodes()) {
      if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub) {
        if (auto child = node.get_subnode_io()) {
          instantiated.emplace(child->get_name());
        }
      }
    }
  }
  for (const auto& module : held.modules) {
    if (!instantiated.contains(module)) {
      held.roots.insert(module);
    }
  }
  // Claim the union first: a crash between the two writes leaves the record
  // over-claiming this design's own leftovers (still prunable), never missing a
  // module the saved library already holds.
  auto owners = read_lg_owners(lib_path);
  auto& mine = owners[res.lg_owner_design];
  mine.roots.insert(held.roots.begin(), held.roots.end());
  mine.modules.insert(held.modules.begin(), held.modules.end());
  write_lg_owners(lib_path, owners);
  livehd::Hhds_graph_library::save(lib_path);
  // Records do not accumulate: another design's record naming exactly these
  // roots is this design under other seed files (superseded: whatever it held
  // that these roots no longer reach was prunable in this compile), and one
  // whose roots the library no longer holds claims nothing.
  auto& lib = livehd::Hhds_graph_library::instance(lib_path);
  std::erase_if(owners, [&](const auto& entry) {
    const auto& [design, record] = entry;
    if (design == res.lg_owner_design) {
      return false;
    }
    return record.roots == held.roots
           || std::none_of(record.roots.begin(), record.roots.end(), [&lib](const std::string& root) { return lib.find_io(root) != nullptr; });
  });
  owners[res.lg_owner_design] = std::move(held);
  write_lg_owners(lib_path, owners);
}

}  // namespace lhd
