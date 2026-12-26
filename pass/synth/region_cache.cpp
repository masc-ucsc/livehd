// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "region_cache.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "cache_annotations.hpp"
#include "cell.hpp"  // Ntype_op
#include "debug_env.hpp"
#include "diag.hpp"
#include "file_utils.hpp"
#include "graph_library_singleton.hpp"
#include "hash_util.hpp"
#include "hhds/attrs/name.hpp"
#include "json_util.hpp"
#include "node_util.hpp"
#include "rapidjson/document.h"
#include "region_qor.hpp"
#include "semdiff.hpp"  // structural_identical
#include "worker_pool.hpp"

namespace livehd::synth {

namespace {

namespace gu = livehd::graph_util;

// Annotated bodies require an exact node/edge bijection with the same
// annotations on corresponding cells and driver pins.
bool has_mapping_annotations(hhds::Graph& graph) {
  const bool pins = has_driver_annotations(graph);
  if (!pins && !graph.has_attr(attrs::preroute_exclude) && !graph.has_attr(attrs::user_cell)) {
    return false;
  }
  const auto marked = [pins](const hhds::Node_class& node) {
    if (node_annotations(node)) {
      return true;
    }
    return pins && std::ranges::any_of(node.out_sorted_pins(), driver_annotations);
  };
  if (marked(graph.get_input_node()) || marked(graph.get_output_node())) {
    return true;
  }
  for (auto node : graph.body().nodes()) {
    if (marked(node)) {
      return true;
    }
  }
  return false;
}

// Called only under the verified traversal bijection. Internal Sub outputs
// follow their interface names; enclosing graph inputs follow the cache's IO
// identity policy. Other outputs retain their operator-defined numeric ports.
bool same_mapping_annotations(const hhds::Node_class& a, const hhds::Node_class& b, bool matching_io_names) {
  if (node_annotations(a) != node_annotations(b) || (a.attr(attrs::user_cell).has() && a.get_name() != b.get_name())) {
    return false;
  }
  const auto outputs = [matching_io_names](const hhds::Node_class& node) {
    std::vector<std::pair<std::string, unsigned>> marked;
    const bool by_name = gu::type_op_of(node) == Ntype_op::Sub || (node.is_input_node() && matching_io_names);
    for (auto pin : node.out_sorted_pins()) {
      if (const auto flags = driver_annotations(pin)) {
        marked.emplace_back(by_name ? std::string{pin.get_pin_name()} : std::to_string(static_cast<uint32_t>(pin.get_port_id())), flags);
      }
    }
    std::sort(marked.begin(), marked.end());
    return marked;
  };
  return outputs(a) == outputs(b);
}

// LHD_ABC_INCR_DEBUG: print, per region, which compare gate rejected a reuse. A
// reuse-eligible region that misses on a comment-only edit is a bug or a
// determinism gap; this makes the gate visible.
[[nodiscard]] bool incr_debug() {
  static const bool on = livehd::debug::env<"LHD_ABC_INCR_DEBUG">() != nullptr;
  return on;
}

using hash_util::combine64;
using hash_util::fnv1a64;

std::string digest_key(uint64_t h0, uint64_t h1, std::string_view recipe) { return std::format("{:016x}{:016x}|{}", h0, h1, recipe); }

bool parse_hex64(std::string_view text, uint64_t& value) {
  const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
  return ec == std::errc{} && ptr == text.data() + text.size();
}

// True when `cio` owns REAL logic, not just an IO shell. A Liberty/DFF cell decl
// (and the empty placeholder recreate_child_decl leaves behind) has no body
// node; abc_map's shared input-bit splitter def does. The two must be carried
// through the cache differently: a cell is re-declared, a bodied helper def has
// to be COPIED with its body or the reused region reads undriven bits.
bool has_body_logic(const hhds::GraphIO& cio) {
  auto g = const_cast<hhds::GraphIO&>(cio).get_graph();
  if (!g) {
    return false;
  }
  for ([[maybe_unused]] auto n : g->body().nodes()) {
    return true;
  }
  return false;
}

// Exact decl equality, in declaration order: every port's name, port id,
// loop_break, width and sign -- everything recreate_child_decl clones. Not a
// hash and not a cache key: it only decides whether a stored decl is still the
// one the fresh pre-body resolves against.
bool same_io_decls(const hhds::GraphIO& a, const hhds::GraphIO& b) {
  auto same = [](const std::vector<hhds::GraphIO::DeclaredIoPin>& x, const std::vector<hhds::GraphIO::DeclaredIoPin>& y) {
    return std::equal(x.begin(), x.end(), y.begin(), y.end(), [](const auto& p, const auto& q) {
      return p.name == q.name && p.port_id == q.port_id && p.loop_break == q.loop_break && p.bits == q.bits && p.unsign == q.unsign;
    });
  };
  return same(a.get_input_pin_decls(), b.get_input_pin_decls()) && same(a.get_output_pin_decls(), b.get_output_pin_decls());
}

// What recreate_child_decl does with a decl already present under the name.
enum class Existing_decl {
  keep,     // find-or-skip: shared across parents, or a real bodied def -- never clobber
  refresh,  // replace an IO-only decl whose interface differs from `cio`
};

// Re-declare a Sub's child def (`cio`) into `dst`, cloning its IO
// (names/widths/signs/port-ids/loop_break) -- never a copy_from (which asserts on
// a body-less decl). `with_body` mints an empty body: REQUIRED in a cache library
// so the decl survives the save/load round-trip, but OMITTED for an output netlist
// library where a body-less blackbox is what the fresh mapping (blackbox_io)
// produces -- so a reused cell decl is byte-for-byte what a cold map would emit.
//
// `Existing_decl::refresh` is for the cached PRE library only (see
// copy_pre_children): a same-named child whose interface changed must not keep
// its old decl, or every cached parent pre-body that instantiates it resolves
// the old ports and never compares equal again. A decl with body logic is never
// replaced (it is not a placeholder this cache minted). The replacement reuses
// the deleted name's gid (GraphLibrary::create_io), so every cached Sub that
// references the child keeps resolving. Returns true iff an existing decl was
// REPLACED (the caller must then distrust other rows that resolve it).
bool recreate_child_decl(hhds::GraphLibrary& dst, const hhds::GraphIO& cio, bool with_body, Existing_decl existing_decl = Existing_decl::keep) {
  std::string cname{cio.get_name()};
  bool replaced = false;
  if (auto existing = dst.find_io(cname)) {
    if (existing_decl == Existing_decl::keep || same_io_decls(*existing, cio) || has_body_logic(*existing)) {
      return false;
    }
    if (incr_debug()) {
      std::print("[abc-incr] REFRESH child decl {} -- interface changed\n", cname);
    }
    dst.delete_graphio(existing);
    replaced = true;
  }
  auto io = dst.create_io(cname);
  for (const auto& p : cio.get_input_pin_decls()) {
    io->add_input(p.name, p.port_id, p.loop_break);
    if (p.bits != 0) {
      io->set_bits(p.name, p.bits);
    }
    io->set_unsign(p.name, p.unsign);
  }
  for (const auto& p : cio.get_output_pin_decls()) {
    io->add_output(p.name, p.port_id, p.loop_break);
    if (p.bits != 0) {
      io->set_bits(p.name, p.bits);
    }
    io->set_unsign(p.name, p.unsign);
  }
  if (with_body) {
    io->create_graph()->commit();  // empty body: persists across the cache save/load
  }
  return replaced;
}

}  // namespace

// ---------------------------------------------------------------------------
// Region_cache
// ---------------------------------------------------------------------------

Region_cache::Region_cache(std::string dir, uint64_t salt, bool scoped_libraries)
    : dir_(std::move(dir)), pre_dir_(dir_ + "_pre"), salt_(salt), scoped_libraries_(scoped_libraries) {
  if (!scoped_libraries_) {
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    std::filesystem::create_directories(pre_dir_, ec);
  }

  std::ifstream in(dir_ + "/abc_cache.json", std::ios::binary);
  if (!in) {
    return;
  }
  std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  rapidjson::Document doc;
  doc.Parse(body.data(), body.size());
  // A corrupt, old-schema or wrong-salt file starts the cache cold -- it is only
  // ever a speedup, never a source of truth.
  if (doc.HasParseError() || !doc.IsObject()) {
    return;
  }
  if (auto s = doc.FindMember("schema"); s == doc.MemberEnd() || !s->value.IsInt() || s->value.GetInt() != 4) {
    return;
  }
  const std::string want = std::format("{:016x}", salt_);
  if (auto s = doc.FindMember("salt"); s == doc.MemberEnd() || !s->value.IsString() || want != s->value.GetString()) {
    if (incr_debug()) {
      std::print("[abc-incr] cache {} discarded: salt {} != {}\n", dir_, s != doc.MemberEnd() && s->value.IsString() ? s->value.GetString() : "?", want);
    }
    return;
  }
  auto r = doc.FindMember("regions");
  if (r == doc.MemberEnd() || !r->value.IsObject()) {
    return;
  }
  for (auto it = r->value.MemberBegin(); it != r->value.MemberEnd(); ++it) {
    if (!it->value.IsObject()) {
      continue;
    }
    Row row;
    const auto& v = it->value;
    auto gets = [&](const char* k) -> std::string {
      auto m = v.FindMember(k);
      return m != v.MemberEnd() && m->value.IsString() ? m->value.GetString() : std::string{};
    };
    auto arr = [&](const char* k, std::vector<std::string>& into) {
      if (auto m = v.FindMember(k); m != v.MemberEnd() && m->value.IsArray()) {
        for (const auto& e : m->value.GetArray()) {
          if (e.IsString()) {
            into.emplace_back(e.GetString());
          }
        }
      }
    };
    row.module = gets("module");
    row.pre = gets("pre");
    row.recipe = gets("recipe");
    row.evidence_file = gets("evidence_file");
    if (auto m = v.FindMember("evidence_bytes"); m != v.MemberEnd() && m->value.IsUint64()) {
      row.evidence_bytes = m->value.GetUint64();
    }
    if (!parse_hex64(gets("evidence_hash"), row.evidence_hash)) {
      row.evidence_file.clear();
    }
    arr("in", row.in);
    arr("out", row.out);
    if (auto m = v.FindMember("gates"); m != v.MemberEnd() && m->value.IsInt()) {
      row.gates = m->value.GetInt();
    }
    if (auto m = v.FindMember("area"); m != v.MemberEnd() && m->value.IsNumber()) {
      row.area = m->value.GetDouble();
    }
    if (auto m = v.FindMember("delay"); m != v.MemberEnd() && m->value.IsNumber()) {
      row.delay = static_cast<float>(m->value.GetDouble());
    }
    if (auto m = v.FindMember("delay_ps"); m != v.MemberEnd() && m->value.IsBool()) {
      row.delay_ps = m->value.GetBool();
    }
    if (auto m = v.FindMember("logic_depth"); m != v.MemberEnd() && m->value.IsInt()) {
      row.logic_depth = m->value.GetInt();
    }
    row.crit_output = gets("crit_output");
    row.io_env = gets("io_env");
    row.crit_src = gets("crit_src");
    row.structure = gets("structure");
    if (auto m = v.FindMember("cover"); m != v.MemberEnd() && m->value.IsArray() && !row.structure.empty()) {
      row.cover.reserve(m->value.Size());
      for (const auto& literal : m->value.GetArray()) {
        row.cover.push_back(literal.IsUint() ? literal.GetUint() : std::numeric_limits<uint32_t>::max());
      }
    }
    if (auto m = v.FindMember("div_blackbox"); m != v.MemberEnd() && m->value.IsInt()) {
      row.div_blackbox = m->value.GetInt();
    }
    if (auto m = v.FindMember("search"); m != v.MemberEnd() && m->value.IsArray() && m->value.Size() == 5) {
      const auto& s = m->value;
      if (s[0].IsString() && s[1].IsUint() && s[2].IsBool() && s[3].IsBool() && s[4].IsUint64()) {
        row.search = {s[0].GetString(), s[1].GetUint(), s[2].GetBool(), s[3].GetBool(), s[4].GetUint64()};
      }
    }
    const auto digest = gets("digest");
    if (digest.size() == 32 && parse_hex64(std::string_view{digest}.substr(0, 16), row.digest0) && parse_hex64(std::string_view{digest}.substr(16), row.digest1)
        && (row.digest0 != 0 || row.digest1 != 0)) {
      row.digest_valid = true;
    }
    if (!row.module.empty() && !row.pre.empty()) {
      rows_.emplace(it->name.GetString(), std::move(row));
    }
  }
  for (const auto& [name, row] : rows_) {
    if (row.digest_valid) {
      digest_index_[digest_key(row.digest0, row.digest1, row.recipe)].push_back(name);
    }
  }
}

namespace {
hhds::GraphLibrary& scoped_library(std::unique_ptr<hhds::GraphLibrary>& holder, const std::string& path) {
  if (!holder) {
    holder = std::make_unique<hhds::GraphLibrary>();
    if (std::filesystem::is_regular_file(std::filesystem::path(path) / "library.txt")) {
      holder->load(path);
    }
  }
  return *holder;
}
}  // namespace

hhds::GraphLibrary& Region_cache::lib() { return scoped_libraries_ ? scoped_library(scoped_mapped_, dir_) : livehd::Hhds_graph_library::instance(dir_); }
hhds::GraphLibrary& Region_cache::cached_pre_lib() {
  return scoped_libraries_ ? scoped_library(scoped_pre_, pre_dir_) : livehd::Hhds_graph_library::instance(pre_dir_);
}

Region_cache::Logic Region_cache::read_logic(hhds::Graph* pre_body) {
  const auto digest = livehd::semdiff::canonical_digest(pre_body, {}, livehd::semdiff::Sub_fold::interface, /*matching_io_names=*/false);
  return {.digest0 = digest.h0, .digest1 = digest.h1, .digest_valid = digest.valid, .annotated = has_mapping_annotations(*pre_body)};
}

Region_cache::Proof Region_cache::prove(const Row& row, const livehd::partition::Region_body& rb, hhds::Graph* pre_body, hhds::Graph* cached_pre,
                                        bool numeric_ports, bool annotated) {
  const auto cached_io = cached_pre->get_io();
  const bool cross_name = row.module != rb.module_name;
  bool compare_ids = cross_name;
  if (!cross_name) {
    // replace_body_from binds by ID. Require identical port layout.
    // BSYN may reuse an anonymous boundary whose producer hash moved
    // only after proving the pre-bodies equal with the SAME positional
    // comparison used for digest-discovered cross-name matches.
    auto fresh_io = pre_body->get_io();
    auto same_layout = [&](const auto& cached, const auto& fresh, std::string_view prefix) {
      if (cached.size() != fresh.size()) {
        return false;
      }
      const auto generated = [&](std::string_view port) {
        return port.size() == 18 && port.starts_with(prefix) && port.find_first_not_of("0123456789abcdef", 2) == std::string_view::npos;
      };
      absl::flat_hash_map<hhds::Port_id, const hhds::GraphIO::DeclaredIoPin*> ports;
      for (const auto& port : cached) {
        ports.emplace(port.port_id, &port);
      }
      for (const auto& port : fresh) {
        auto it = ports.find(port.port_id);
        if (it == ports.end()) {
          return false;
        }
        const auto& old = *it->second;
        if (old.name != port.name) {
          if (!numeric_ports || !generated(old.name) || !generated(port.name)) {
            return false;
          }
          compare_ids = true;
        }
        if (numeric_ports && (old.bits != port.bits || old.unsign != port.unsign || old.loop_break != port.loop_break)) {
          return false;
        }
      }
      return true;
    };
    if (!cached_io || !fresh_io || !same_layout(cached_io->get_input_pin_decls(), fresh_io->get_input_pin_decls(), "i_")
        || !same_layout(cached_io->get_output_pin_decls(), fresh_io->get_output_pin_decls(), "o_")) {
      return {.why = "same-name boundary changed numeric port layout"};
    }
  }
  // The structural compare: name-blind on internal temporaries, name-anchored
  // on IO + state. The digest only found this candidate; this exact proof is
  // what authorizes reuse.
  livehd::semdiff::Semdiff_options so;
  so.matching_names = true;
  so.matching_io_names = !compare_ids;
  so.blackbox_subs = livehd::debug::env<"LHD_ABC_INCR_NO_BLACKBOX">() == nullptr;
  so.verbose = incr_debug() && livehd::debug::env<"LHD_ABC_INCR_VERBOSE">() != nullptr;
  if (annotated || has_mapping_annotations(*cached_pre)) {
    // The logical fast path deliberately ignores these physical annotations.
    // Verify every marked location under an exact graph bijection instead;
    // adding, removing, or moving a marker must invalidate the cache.
    if (!livehd::semdiff::structural_equivalent_traversal(cached_pre, pre_body, so,
                                                          [&](const auto& a, const auto& b) { return same_mapping_annotations(a, b, so.matching_io_names); })) {
      return {.why = "mapping annotations or exact structural correspondence changed"};
    }
  } else if (!livehd::semdiff::structural_identical(cached_pre, pre_body, so)) {
    bool rescued = livehd::debug::env<"LHD_ABC_INCR_NO_TRAVERSAL">() == nullptr && livehd::semdiff::structural_equivalent_traversal(cached_pre, pre_body, so);
    if (!rescued) {
      if (incr_debug()) {
        auto m = livehd::semdiff::structural_match(cached_pre, pre_body, so);
        std::print(
            "[abc-incr] MISS {} -- structural NOT equal (a_unmatched={} b_unmatched={} cut_violated={} cut_unknown={} "
            "seed_pairs={} full_pairs={})\n",
            rb.module_name, m.a_unmatched, m.b_unmatched, m.cut_violated, m.cut_unknown, m.state.seed_pairs, m.state.full_pairs);
      }
      return {};
    }
    if (incr_debug()) {
      std::print("[abc-incr] RESCUE {} -- exact traversal proved equivalent past a stalled signature\n", rb.module_name);
    }
  }
  return {.same = true, .by_position = compare_ids};
}

void Region_cache::prove_ahead(std::span<const livehd::partition::Region_body* const> regions, bool numeric_ports, unsigned threads,
                               const std::function<void(const livehd::partition::Region_body&, const Row&)>& proven) {
  ahead_.clear();
  struct Pair {
    const livehd::partition::Region_body* rb;
    const Row* row;
    Ahead found;
  };
  std::vector<Pair> pairs;
  for (const auto* rb : regions) {
    if (const auto at = rows_.find(rb->module_name); at != rows_.end() && rb->reuse_eligible && rb->pre_body) {
      pairs.push_back({rb, &at->second, {}});
    }
  }
  if (pairs.empty()) {
    return;
  }
  // The large regions first: one left for the end would run alone.
  std::ranges::stable_sort(pairs, std::greater{}, [](const Pair& pair) { return pair.rb->nodes.size(); });
  // Load the two libraries before the workers share them. They lock the access to their bodies, and each body has one reader.
  auto& bodies = cached_pre_lib();
  auto& netlists = lib();
  parallel_for_each(pairs.size(), std::min<size_t>(std::max(1U, threads), pairs.size()), [&] {
    return [&](size_t i) {
      auto& [rb, row, found] = pairs[i];
      found.of = rb->pre_body;
      found.logic = read_logic(rb->pre_body);
      const auto io = bodies.find_io(row->pre);
      const auto cached = io ? io->get_graph() : nullptr;
      if (!cached) {
        return;
      }
      found.proof = prove(*row, *rb, rb->pre_body, cached.get(), numeric_ports, found.logic.annotated);
      if (!found.proof->same) {
        return;
      }
      if (const auto netlist = row->in_outlib ? nullptr : netlists.find_io(row->module)) {
        (void)netlist->get_graph();  // reuse_hit copies it
      }
      if (proven) {
        proven(*rb, *row);
      }
    };
  });
  for (auto& [rb, row, found] : pairs) {
    ahead_.emplace(rb->module_name, std::move(found));
  }
}

Region_cache::Compare_result Region_cache::lookup_compare(const livehd::partition::Region_body& rb, hhds::Graph* pre_body, std::string_view recipe,
                                                          bool numeric_ports) {
  Compare_result res;
  auto dbg = [&](std::string_view why) {
    if (incr_debug()) {
      std::print("[abc-incr] MISS {} -- {}\n", rb.module_name, why);
    }
  };
  if (!rb.reuse_eligible) {
    dbg("reuse-ineligible (automorphic boundary)");
    return res;
  }
  if (pre_body == nullptr) {
    dbg("pre-body rebuild failed");
    return res;
  }
  std::optional<Ahead> ahead;
  if (const auto at = ahead_.find(rb.module_name); at != ahead_.end()) {
    if (at->second.of == pre_body) {
      ahead = at->second;
    }
    ahead_.erase(at);
  }
  const auto logic = ahead ? ahead->logic : read_logic(pre_body);
  std::vector<const Row*> candidates;
  if (auto it = rows_.find(rb.module_name); it != rows_.end()) {
    candidates.push_back(&it->second);
  }
  if (logic.digest_valid) {
    if (auto it = digest_index_.find(digest_key(logic.digest0, logic.digest1, recipe)); it != digest_index_.end()) {
      for (const auto& name : it->second) {
        if (name == rb.module_name) {
          continue;
        }
        if (auto row = rows_.find(name); row != rows_.end()) {
          candidates.push_back(&row->second);
        }
      }
    }
  }
  if (candidates.empty()) {
    dbg("no same-name or same-digest cached row");
    return loaded_snapshot_ ? loaded_snapshot_->lookup_compare(rb, pre_body, recipe, numeric_ports) : res;
  }

  for (const Row* candidate : candidates) {
    const Row& row = *candidate;
    const bool cross_name = row.module != rb.module_name;
    if (row.recipe != recipe) {
      if (incr_debug()) {
        // From the start of the setting (`|name=value`) that differs.
        const auto at = static_cast<size_t>(std::ranges::mismatch(row.recipe, recipe).in1 - row.recipe.begin());
        const auto from = std::min(row.recipe.rfind('|', at), at);
        dbg(std::format("recipe '{}' was '{}'", recipe.substr(from, 120), std::string_view(row.recipe).substr(from, 120)));
      }
      continue;
    }
    // Same-name reuse predates the digest and remains governed by the exact
    // comparison. A digest is a cross-name discovery index, never a rejection
    // oracle for the established path.
    if (cross_name && (!logic.digest_valid || !row.digest_valid || logic.digest0 != row.digest0 || logic.digest1 != row.digest1)) {
      continue;
    }
    auto pio = cached_pre_lib().find_io(row.pre);
    if (!pio) {
      continue;
    }
    auto cached_pre = pio->get_graph();
    if (!cached_pre) {
      continue;
    }

    if (!row.stored_this_run && instantiates_refreshed_child(cached_pre.get())) {
      dbg("cached pre-body instantiates a child whose interface changed this run");
      continue;
    }
    const auto proof = !cross_name && ahead && ahead->proof ? *ahead->proof : prove(row, rb, pre_body, cached_pre.get(), numeric_ports, logic.annotated);
    if (!proof.same) {
      if (!proof.why.empty()) {
        dbg(proof.why);
      }
      continue;
    }

    // A stable-name stitch: a missing port is a miss, never a guess.
    absl::flat_hash_set<std::string_view> fin, fout;
    fin.reserve(rb.inputs.size());
    fout.reserve(rb.outputs.size());
    for (const auto& p : rb.inputs) {
      fin.insert(p.name);
    }
    for (const auto& p : rb.outputs) {
      fout.insert(p.name);
    }
    bool ports_match = row.in.size() == fin.size() && row.out.size() == fout.size();
    if (!proof.by_position) {
      for (const auto& s : row.in) {
        ports_match &= fin.contains(s);
      }
      for (const auto& s : row.out) {
        ports_match &= fout.contains(s);
      }
    }
    if (!ports_match) {
      continue;
    }

    res.hit = true;
    res.row = &row;
    if (!proof.by_position) {
      res.crit_output = fout.contains(row.crit_output) ? row.crit_output : std::string{};
    } else if (!row.crit_output.empty()) {
      auto cached_io = cached_pre->get_io();
      auto fresh_io = pre_body->get_io();
      if (cached_io && fresh_io) {
        // Port_invalid must stay unmatched: without the guard an unresolvable
        // cached name falls through to whatever fresh decl happens to carry an
        // invalid port id, which is a GUESS at the critical output -- the same
        // "a missing port is a miss, never a guess" rule the stitch above keeps.
        hhds::Port_id crit_pid = hhds::Port_invalid;
        for (const auto& decl : cached_io->get_output_pin_decls()) {
          if (decl.name == row.crit_output) {
            crit_pid = decl.port_id;
            break;
          }
        }
        if (crit_pid != hhds::Port_invalid) {
          for (const auto& decl : fresh_io->get_output_pin_decls()) {
            if (decl.port_id == crit_pid) {
              res.crit_output = decl.name;
              break;
            }
          }
        }
      }
    }
    return res;
  }
  dbg("cached candidates failed exact comparison");
  return loaded_snapshot_ ? loaded_snapshot_->lookup_compare(rb, pre_body, recipe, numeric_ports) : res;
}

// Copy the pre-body's body-less Sub child DECLS into the cache library alongside
// the pre-body itself. copy_from(pre_lib, pre_name) brings only the module, not
// the decls its Subs reference -- so without this the CACHED pre-body's Subs
// cannot resolve get_subnode_io(), and the compare's IO signature (folded from
// those decls) is present on the fresh side but absent on the cached side, a false
// cut_violated on every recompile. The children are IO-only decls (cheap); a Sub
// keyed by its stable subgraph NAME then resolves identically on both sides.
//
// A child that keeps its name but changes its interface (a region whose
// boundary port was renamed or resized by an edit) REFRESHES its decl here.
// Keeping the old decl made the just-stored parent's cached pre-body resolve
// the OLD ports -- a structural mismatch against every later unchanged run, so
// the parent missed (and was re-mapped) forever. The library holds one decl per
// name and every fresh parent resolves the current interface, so a row still
// built against the old one could not hit through the old decl either. It must
// not hit through the NEW one: its Sub pins (widths, port ids) were mapped for
// a boundary the decl no longer describes, and the blackbox compare reads the
// Sub's port names and widths from the decl. So the refreshed name is recorded
// and every row this run did not store that instantiates it is refused by
// lookup_compare and dropped before persisting. An unchanged child (equal decl)
// is left untouched, so the rows sharing it keep hitting.
void Region_cache::copy_pre_children(const livehd::partition::Region_body& rb, hhds::GraphLibrary& src_pre_lib) {
  if (rb.pre_body == nullptr) {
    return;
  }
  (void)src_pre_lib;  // recreated directly (below), not copy_from'd -- see why
  // Into cached_pre_lib(), which holds ONLY pre-bodies + their child decls (no
  // mapped bodies to shadow them), so the cached parent pre-body's Subs resolve to
  // the SAME interface the fresh side sees. RECREATE each child as an IO decl with
  // an EMPTY body rather than copy_from: copy_from calls get_graph() which ASSERTS
  // on a body-less decl (graph.hpp get_graph "unknown gid"; opt silently
  // misbehaves), and a body (even empty) is also what makes the decl survive the
  // cache save/load round-trip. create_io mints the same name-hash gid the copied
  // pre-body's Sub already references, so resolution lines up.
  auto& l = cached_pre_lib();
  for (auto n : rb.pre_body->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    if (auto cio = n.get_subnode_io()) {
      // Empty body: survives cache save/load. Refresh: see above.
      if (recreate_child_decl(l, *cio, /*with_body=*/true, Existing_decl::refresh)) {
        refreshed_children_.emplace(cio->get_name());
      }
    }
  }
}

bool Region_cache::instantiates_refreshed_child(hhds::Graph* pre) const {
  if (pre == nullptr || refreshed_children_.empty()) {
    return false;
  }
  for (auto n : pre->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    if (auto cio = n.get_subnode_io(); cio && refreshed_children_.contains(cio->get_name())) {
      return true;
    }
  }
  return false;
}

void Region_cache::drop_rows_on_refreshed_children() {
  if (refreshed_children_.empty()) {
    return;
  }
  // Only rows loaded from disk can predate a refresh: everything this run
  // stored resolved the same (current) child interfaces as its fresh side.
  std::vector<std::string> stale;
  for (const auto& [name, row] : rows_) {
    if (row.stored_this_run) {
      continue;
    }
    auto pio = cached_pre_lib().find_io(row.pre);
    auto pre = pio ? pio->get_graph() : nullptr;
    if (pre && instantiates_refreshed_child(pre.get())) {
      stale.push_back(name);
    }
  }
  for (const auto& name : stale) {
    if (incr_debug()) {
      std::print("[abc-incr] DROP {} -- cached pre-body instantiates a child whose interface changed\n", name);
    }
    rows_.erase(name);
  }
}

// Copy the MAPPED body's leaf-cell Sub child decls (liberty cells, DFF cells --
// declared into `outlib` only lazily when a region MAPS, via abc_map's
// blackbox_io) into lib() next to the mapped body, so the cached body is
// self-contained. Without this, an all-HIT recompile never maps any region, so
// the cells are never declared and the reused netlist drops them at emission /
// cannot be encoded for LEC (they resolve get_subnode_io to nothing). A bodied
// child region already sits in lib() under its own name (stored children-first),
// so `recreate_child_decl`'s find-or-skip leaves it untouched -- only the leaf
// blackbox cells are added.
void Region_cache::copy_mapped_children(std::string_view module_name, hhds::GraphLibrary& outlib) {
  auto mio = outlib.find_io(module_name);
  if (!mio) {
    return;
  }
  auto mapped = mio->get_graph();
  if (!mapped) {
    return;
  }
  auto& l = lib();
  for (auto n : mapped->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    if (auto cio = n.get_subnode_io()) {  // resolves in outlib (cells declared during this map)
      const std::string cname{cio->get_name()};
      if (l.find_io(cname) == nullptr && has_body_logic(*cio)) {
        if (l.copy_from(outlib, cname)) {
          continue;  // bodied helper def (input-bit splitter): keep its LOGIC
        }
      }
      recreate_child_decl(l, *cio, /*with_body=*/true);
    }
  }
}

bool Region_cache::store(const livehd::partition::Region_body& rb, hhds::GraphLibrary& pre_lib, std::string_view pre_name, const Region_qor& q,
                         std::string_view recipe, hhds::GraphLibrary* outlib) {
  // The pre-abc body (in pre_lib under pre_name) is copied NOW, into the
  // SEPARATE pre-body library: `pre_lib` is a per-region throwaway the
  // partitioner destroys the moment this callback returns. The two cache
  // libraries are kept apart so a mapped child body never shadows a parent
  // pre-body's Sub child decl of the same name (see cached_pre_lib).
  //
  // The MAPPED body is NOT copied: it stays in `outlib` for the rest of the run
  // and save() flushes it from there, so the mapping phase never holds two
  // copies of every netlist (see the header, and Row::in_outlib for how same-run
  // reuse finds it in the meantime).
  if (outlib == nullptr || outlib->find_io(rb.module_name) == nullptr) {
    return false;  // nothing to defer: keep store()'s false-on-failure contract
  }
  if (saved_generation_readable_ && !loaded_snapshot_) {
    auto previous = rows_.find(rb.module_name);
    if (previous != rows_.end() && !previous->second.in_outlib) {
      // The on-disk generation is still unchanged until save/freeze. Its
      // private pre library avoids the mutable cached_pre_lib() that store
      // overwrites below. Bodies stay lazy; do not duplicate every netlist.
      loaded_snapshot_ = std::make_unique<Region_cache>(dir_, salt_, true);
    }
  }
  if (!cached_pre_lib().copy_from(pre_lib, std::string{pre_name})) {
    return false;
  }
  copy_pre_children(rb, pre_lib);
  outlib_ = outlib;

  Row row;
  row.module = rb.module_name;
  row.pre = std::string{pre_name};
  row.recipe = std::string{recipe};
  row.in.reserve(rb.inputs.size());
  row.out.reserve(rb.outputs.size());
  for (const auto& p : rb.inputs) {
    row.in.push_back(p.name);
  }
  for (const auto& p : rb.outputs) {
    row.out.push_back(p.name);
  }
  row.gates = q.gates;
  row.area = q.area;
  row.delay = q.delay;
  row.delay_ps = q.delay_ps;
  row.logic_depth = q.logic_depth;
  row.crit_output = q.crit_output;
  row.crit_src = q.crit_src;
  row.structure = q.structure;
  row.cover = q.cover;
  row.search = q.search;
  row.div_blackbox = q.div_blackbox;
  if (q.evidence && q.evidence->size() <= max_evidence_bytes) {
    row.evidence = q.evidence;
  }
  const auto digest = livehd::semdiff::canonical_digest(rb.pre_body, {}, livehd::semdiff::Sub_fold::interface, /*matching_io_names=*/false);
  row.digest0 = digest.h0;
  row.digest1 = digest.h1;
  row.digest_valid = digest.valid;
  row.in_outlib = true;  // body still only in `outlib`; save() flushes it
  row.stored_this_run = true;

  ahead_.erase(rb.module_name);
  rows_[rb.module_name] = std::move(row);
  const auto& stored = rows_.at(rb.module_name);
  if (stored.digest_valid) {
    digest_index_[digest_key(stored.digest0, stored.digest1, stored.recipe)].push_back(rb.module_name);
  }
  dirty_ = true;
  return true;
}

bool Region_cache::store_pre(const livehd::partition::Region_body& rb, hhds::GraphLibrary& pre_lib, std::string_view pre_name, std::string_view recipe) {
  if (!cached_pre_lib().copy_from(pre_lib, std::string{pre_name})) {
    return false;
  }
  copy_pre_children(rb, pre_lib);
  Row row;
  row.module = rb.module_name;
  row.pre = std::string{pre_name};
  row.recipe = std::string{recipe};
  row.stored_this_run = true;
  const auto digest = livehd::semdiff::canonical_digest(rb.pre_body, {}, livehd::semdiff::Sub_fold::interface, /*matching_io_names=*/false);
  row.digest0 = digest.h0;
  row.digest1 = digest.h1;
  row.digest_valid = digest.valid;
  row.in.reserve(rb.inputs.size());
  row.out.reserve(rb.outputs.size());
  for (const auto& p : rb.inputs) {
    row.in.push_back(p.name);
  }
  for (const auto& p : rb.outputs) {
    row.out.push_back(p.name);
  }
  rows_[rb.module_name] = std::move(row);
  const auto& stored = rows_.at(rb.module_name);
  if (stored.digest_valid) {
    digest_index_[digest_key(stored.digest0, stored.digest1, stored.recipe)].push_back(rb.module_name);
  }
  dirty_ = true;
  return true;
}

bool Region_cache::reuse_hit(const livehd::partition::Region_body& rb, const Compare_result& res, hhds::GraphLibrary* outlib) {
  if (!res.hit || res.row == nullptr || outlib == nullptr) {
    return false;  // no output library -> nowhere to install the reused body (deref'd below)
  }
  // A row stored EARLIER IN THIS RUN still has its mapped body only in `outlib`
  // (store() defers the cache-library copy to save()); a row loaded from disk
  // has it in lib(). Same-run reuse therefore reads the netlist straight out of
  // the output library -- no second copy has to exist for it to work.
  hhds::GraphLibrary& src = res.row->in_outlib ? *outlib : lib();
  auto mio = src.find_io(res.row->module);
  if (!mio) {
    return false;
  }
  auto mapped = mio->get_graph();
  if (!mapped) {
    return false;
  }
  if (incr_debug()) {
    std::print("[abc-incr] HIT {} <- {} ({})\n", rb.module_name, res.row->module, res.row->in_outlib ? "current output" : "saved cache");
  }
  // Re-declare the reused body's leaf-cell Sub defs (liberty cells, DFF cells)
  // into `outlib` FIRST. On an all-HIT recompile no region maps, so abc_map's
  // blackbox_io never runs and these decls would be absent -- the reused netlist
  // would then drop the cells at Verilog emission and be un-encodable for LEC
  // (issue: dino_synth_lec_synth / lhd_abc_incr_test). Body-less, exactly as a
  // cold map's blackbox_io produces (their behavior comes from the Liberty
  // models at LEC / the library at synthesis). A bodied child region already sits
  // in `outlib` (stored children-first), so find-or-skip leaves it untouched.
  for (auto n : mapped->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    if (auto cio = n.get_subnode_io()) {  // resolves in `src` (copy_mapped_children stored it)
      const std::string cname{cio->get_name()};
      if (outlib->find_io(cname) == nullptr && has_body_logic(*cio)) {
        // Bodied helper def (input-bit splitter): a decl-only clone would emit
        // an EMPTY module and the reused region's inputs would read undriven.
        // Unreachable when src IS outlib -- the child already resolves there.
        if (outlib->copy_from(src, cname)) {
          continue;
        }
      }
      recreate_child_decl(*outlib, *cio, /*with_body=*/false);
    }
  }
  // Fill the freshly-partitioned region shell IN PLACE from the cached mapped
  // body (no clone, no port stitch; the name-hash gid and the writer handle stay
  // valid, so the partitioner commits it normally).
  if (!outlib->replace_body_from(rb.module_name, *mapped)) {
    return false;
  }
  ++hits_;
  return true;
}

void Region_cache::follow(std::span<const livehd::partition::Region_body* const> regions) {
  absl::flat_hash_set<std::string_view> present;
  std::vector<const livehd::partition::Region_body*> renamed;
  for (const auto* rb : regions) {
    present.insert(rb->module_name);
    if (!rows_.contains(rb->module_name)) {
      renamed.push_back(rb);
    }
  }
  std::vector<const Row*> gone;
  for (const auto& [name, row] : rows_) {
    if (!row.stored_this_run && !row.search.offers.empty() && !present.contains(name)) {
      gone.push_back(&row);
    }
  }
  if (renamed.empty() || gone.empty()) {
    return;
  }
  std::ranges::sort(gone, {}, &Row::module);
  absl::flat_hash_map<std::string_view, std::vector<size_t>> with;  // port -> the rows that have it
  for (size_t i = 0; i < gone.size(); ++i) {
    for (const auto* ports : {&gone[i]->in, &gone[i]->out}) {
      for (const auto& port : *ports) {
        with[port].push_back(i);
      }
    }
  }
  const auto definition = [](std::string_view region) { return region.substr(0, region.rfind("__")); };
  for (const auto* rb : renamed) {
    std::vector<size_t> shared(gone.size());
    for (const auto* ports : {&rb->inputs, &rb->outputs}) {
      for (const auto& port : *ports) {
        if (const auto at = with.find(port.name); at != with.end()) {
          for (const auto i : at->second) {
            shared[i] += definition(gone[i]->module) == definition(rb->module_name);
          }
        }
      }
    }
    std::vector<size_t> found;
    for (size_t i = 0; i < gone.size(); ++i) {
      if (2 * shared[i] >= std::max<size_t>(1, rb->inputs.size() + rb->outputs.size())) {
        found.push_back(i);
      }
    }
    std::ranges::stable_sort(found, std::greater{}, [&](size_t i) { return shared[i]; });
    auto& searches = follows_[rb->module_name];
    searches.clear();
    for (const auto i : found) {
      searches.push_back(gone[i]->search);
    }
  }
}

const Form_search* Region_cache::last_search(std::string_view module, std::string_view offers) const {
  if (const auto own = rows_.find(module); own != rows_.end() && !own->second.stored_this_run) {
    return own->second.search.offers == offers ? &own->second.search : nullptr;
  }
  if (const auto others = follows_.find(module); others != follows_.end()) {
    if (const auto at = std::ranges::find(others->second, offers, &Form_search::offers); at != others->second.end()) {
      return &*at;
    }
  }
  return nullptr;
}

void Region_cache::refresh_qor(std::string_view module, const Region_qor& q) {
  auto it = rows_.find(std::string{module});
  if (it == rows_.end() || !it->second.in_outlib) {
    return;
  }
  it->second.area = q.area;
  it->second.delay = q.delay;
  it->second.delay_ps = q.delay_ps;
  it->second.gates = q.gates;
  dirty_ = true;
}

bool Region_cache::update_mapped(std::string_view module, hhds::GraphLibrary& outlib, const Region_qor& q, std::string environment) {
  const auto found = rows_.find(std::string(module));
  if (found == rows_.end()) {
    return false;
  }
  outlib_ = &outlib;
  found->second.in_outlib = true;
  found->second.io_env = std::move(environment);
  refresh_qor(module, q);
  return true;
}

void Region_cache::freeze_pending() {
  // After freezing, lib() may contain the new owner of an old name. A previous
  // row must no longer direct reuse_hit to that name in the changed library.
  loaded_snapshot_.reset();
  saved_generation_readable_ = false;
  if (!dirty_) {
    return;
  }
  // Flush the bodies store() deferred. Doing it here, once, is what keeps the
  // mapping phase down to ONE copy of each mapped netlist: `outlib` owns them
  // while ABC is live, and the duplicate only exists after the last region is
  // done. A body that has gone missing drops its row rather than persisting a
  // metadata entry the next run would compare against and then fail to reuse.
  if (outlib_ != nullptr) {
    std::vector<std::string> lost;
    for (auto& [name, row] : rows_) {
      if (!row.in_outlib) {
        continue;
      }
      if (!lib().copy_from(*outlib_, row.module)) {
        lost.push_back(name);
        continue;
      }
      copy_mapped_children(row.module, *outlib_);  // self-contain the leaf-cell decls
      row.in_outlib = false;
    }
    for (const auto& name : lost) {
      rows_.erase(name);
    }
  }
}

void Region_cache::save() { save_to(dir_, false); }

bool Region_cache::stage_snapshot(const std::string& directory) {
  if (!dirty_) {
    return false;
  }
  // Materialize old lazy bodies before saving elsewhere. This avoids relying
  // on the library's best-effort pending-body directory copy for a transaction.
  for (auto* library : {&lib(), &cached_pre_lib()}) {
    for (auto gid : library->all_gids()) {
      [[maybe_unused]] auto graph = library->get_graph(gid);
    }
  }
  save_to(directory, true);
  return true;
}

std::shared_ptr<const std::string> Region_cache::read_evidence(const Row& row) const {
  if (row.evidence) {
    return row.evidence->size() <= max_evidence_bytes ? row.evidence : nullptr;
  }
  const std::filesystem::path relative(row.evidence_file);
  // Only our generated two-component paths are admitted, never traversal or
  // absolute paths from a damaged manifest.
  if (relative.empty() || relative.is_absolute() || relative.parent_path().parent_path() != "" || !relative.parent_path().string().starts_with("evidence-")
      || relative.filename().extension() != ".json" || row.evidence_bytes == 0 || row.evidence_bytes > max_evidence_bytes) {
    return nullptr;
  }
  std::ifstream input(std::filesystem::path(dir_) / relative, std::ios::binary | std::ios::ate);
  if (!input || input.tellg() != static_cast<std::streamoff>(row.evidence_bytes)) {
    return nullptr;
  }
  input.seekg(0);
  auto data = std::make_shared<std::string>(row.evidence_bytes, '\0');
  input.read(data->data(), static_cast<std::streamsize>(data->size()));
  if (!input || input.peek() != std::char_traits<char>::eof() || fnv1a64(*data) != row.evidence_hash) {
    return nullptr;
  }
  return data;
}

void Region_cache::save_to(const std::string& directory, bool strict) {
  if (!dirty_) {
    return;
  }
  freeze_pending();
  drop_rows_on_refreshed_children();  // never persist a row the refreshed decls would misread
  std::vector<const std::string*> keys;
  keys.reserve(rows_.size());
  for (const auto& [k, v] : rows_) {
    (void)v;
    keys.emplace_back(&k);
  }
  std::sort(keys.begin(), keys.end(), [](const auto* a, const auto* b) { return *a < *b; });

  std::filesystem::create_directories(directory);
  std::string evidence_directory;
  size_t evidence_index = 0;

  std::string out = std::format("{{\"schema\":4,\"salt\":\"{:016x}\",\"regions\":{{", salt_);
  bool first = true;
  for (const auto* k : keys) {
    const auto& r = rows_.at(*k);
    std::string evidence_file;
    auto evidence = read_evidence(r);
    if (evidence && !evidence->empty()) {
      if (evidence_directory.empty()) {
        evidence_directory = directory + "/evidence-XXXXXX";
        if (mkdtemp(evidence_directory.data()) == nullptr) {
          throw std::runtime_error("cannot stage synthesis cache evidence directory");
        }
      }
      evidence_file = (std::filesystem::path(evidence_directory).filename() / (std::to_string(evidence_index++) + ".json")).string();
      std::ofstream file(std::filesystem::path(directory) / evidence_file, std::ios::binary | std::ios::trunc);
      file.write(evidence->data(), static_cast<std::streamsize>(evidence->size()));
      file.close();
      if (!file) {
        throw std::runtime_error("cannot stage synthesis cache evidence");
      }
    }
    if (!first) {
      out += ",";
    }
    first = false;
    out += std::format("\"{}\":{{\"module\":\"{}\",\"pre\":\"{}\",\"recipe\":\"{}\",\"in\":[", json_util::escape(*k), json_util::escape(r.module),
                       json_util::escape(r.pre), json_util::escape(r.recipe));
    for (size_t i = 0; i < r.in.size(); ++i) {
      out += std::format("{}\"{}\"", i != 0 ? "," : "", json_util::escape(r.in[i]));
    }
    out += "],\"out\":[";
    for (size_t i = 0; i < r.out.size(); ++i) {
      out += std::format("{}\"{}\"", i != 0 ? "," : "", json_util::escape(r.out[i]));
    }
    out += std::format(
        "],\"gates\":{},\"area\":{},\"delay\":{},\"delay_ps\":{},\"logic_depth\":{},\"crit_output\":\"{}\",\"crit_src\":\"{}\","
        "\"div_blackbox\":{},"
        "\"digest\":\"{:"
        "016x}{:016x}\",\"evidence_file\":\"{}\",\"evidence_bytes\":{},\"evidence_hash\":\"{:016x}\"}}",
        r.gates, r.area, r.delay, r.delay_ps, r.logic_depth, json_util::escape(r.crit_output), json_util::escape(r.crit_src), r.div_blackbox, r.digest0,
        r.digest1, json_util::escape(evidence_file), evidence ? evidence->size() : 0, evidence ? fnv1a64(*evidence) : 0);
    out.pop_back();
    if (!r.structure.empty()) {  // -1: a cell that realizes no literal
      out += std::format(",\"structure\":\"{}\",\"cover\":[", json_util::escape(r.structure));
      for (size_t i = 0; i < r.cover.size(); ++i) {
        out += i != 0 ? "," : "";
        out += r.cover[i] == std::numeric_limits<uint32_t>::max() ? std::string{"-1"} : std::to_string(r.cover[i]);
      }
      out += "]";
    }
    if (const auto& s = r.search; !s.offers.empty()) {
      out += std::format(",\"search\":[\"{}\",{},{},{},{}]", json_util::escape(s.offers), s.form, s.later, s.tight, s.size);
    }
    out += std::format(",\"io_env\":\"{}\"}}", json_util::escape(r.io_env));
  }
  out += "}}";

  const std::string path = directory + "/abc_cache.json";
  if (const auto error = file_utils::write_file_atomic(path, out); error) {
    if (strict) {
      throw std::runtime_error("cannot publish staged synthesis cache metadata: " + error.message());
    }
    return;
  }

  if (scoped_libraries_ || strict) {
    lib().save(directory);
    cached_pre_lib().save(directory + "_pre");
  } else {
    livehd::Hhds_graph_library::save(dir_);      // mapped bodies
    livehd::Hhds_graph_library::save(pre_dir_);  // pre-bodies + their Sub child decls
  }
}

uint64_t Region_cache::make_salt(uint64_t engine_salt, std::string_view library_path, bool map_register, Memory_fold memory_fold, uint64_t memory_max_bits,
                                 std::string_view dff_desc) {
  // The caller's engine salt (a backend's generated source salt, which folds
  // pass/synth's) automatically covers mapper/read-back revision changes. Keep the schema tag for persistent on-disk shape changes
  // that older readers cannot parse; stale bodies must never survive either.
  // v3: lgraph-compare cache -- keyed by module name, stores pre+mapped bodies,
  // structural_identical + verbatim recipe instead of a 128-bit digest.
  // v4: mapped body now self-contains its leaf-cell Sub decls (copy_mapped_children)
  // so an all-HIT reuse can re-declare them into outlib -- a v3 cache lacks them.
  // v5: partition boundary INPUT naming is now bidirectional (producer + consumer
  // cone, Proposal 2), so a v4 cache's port names no longer match.
  // v6: the formal-assume don't-care inputs left the salt with the EXDC item
  // -- a v5 salt mixed in two bools that no longer exist.
  // v7: rows carry canonical digests and same-run cross-name reuse is enabled.
  // v9: hashing moved to core/hash_util (canonical FNV offset basis; the local
  // copy used the truncated one) -- every salt/digest value shifted, so the
  // tag is bumped to keep this history honest (v8 values never coexist).
  // v10: the DFF item is the RESOLVED cell descriptor (name:d:clk:q:inverted),
  // and a mapped body may hold QN-cell Subs whose latch carried ~D; a v9 cache
  // keyed on the empty raw option could reuse a true-output cell for an inverted-output selection.
  // v11: mapped gate instances are named by the neutral cell index
  // (g<index>_<cell>, region_writer.cpp), no longer by ABC object ids.
  uint64_t h = fnv1a64("abc-incr-v11");
  h = combine64(h, engine_salt);
  std::ifstream f{std::string{library_path}, std::ios::binary};
  if (f) {
    // Block reads, never istreambuf_iterator: the iterator form goes through the streambuf one character at a time, which on
    // a large merged Liberty costs 143 ms against 9 ms for a read. And never the whole file: a Liberty with CCS tables is
    // gigabytes, and this ran with all of it in memory. FNV-1a chains (the hash of a text is the hash of its parts in order),
    // so the salt is the one the single read gave and existing caches stay valid.
    std::vector<char> block(size_t{4} << 20);
    uint64_t content = fnv1a64(std::string_view{});
    while (f) {
      f.read(block.data(), static_cast<std::streamsize>(block.size()));
      const auto got = f.gcount();
      if (got <= 0) {
        break;
      }
      content = fnv1a64(std::string_view{block.data(), static_cast<size_t>(got)}, content);
    }
    h = combine64(h, content);
  } else {
    h = combine64(h, fnv1a64(library_path));
  }
  h = combine64(h, static_cast<uint64_t>(map_register) << 1U | static_cast<uint64_t>(memory_fold == Memory_fold::Always));
  if (memory_fold == Memory_fold::Sram) {
    h = combine64(h, 0x5372616dULL);  // 'Sram': a different realization of the same memories
  } else if (memory_fold == Memory_fold::SramFit) {
    h = combine64(h, 0x53726146ULL);  // 'SraF': sram with the SRAM-macro-shape fold rule
  }
  if (memory_fold == Memory_fold::Auto || generates_sram(memory_fold)) {
    // Only `auto` reads the threshold, and only `auto` adds an item: the
    // explicit true/false salts stay exactly what they were before the mode
    // existed, so a cache written under them survives.
    h = combine64(h, memory_max_bits);
  }
  h = combine64(h, fnv1a64(dff_desc));
  return h;
}

}  // namespace livehd::synth
