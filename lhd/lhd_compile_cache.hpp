// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "descriptor.hpp"

class Eprp_var;

namespace lhd {

struct Options;
struct Result;

// The compile scope's directory name for these seed files (--top, else the
// first seed's unit), shared with the sim tune store so both live under the same
// `<workdir>/incr/scopes/<kind>/<name>`. `seed_files` must be non-empty.
std::string compile_cache_scope_name(const Options& opts, const std::vector<std::string>& seed_files);

// Pinned by the source scan before graph lookup. Keep capture order and verify
// each deferred tree against this invocation even if another writer republishes.
struct Compile_source {
  std::string name;
  std::string path;
  std::string tree_dir;
  std::string bytes;  // the scanner's captured source, for recovery from a damaged tree
  uint64_t    semantic_hash;
  std::map<std::string, std::string> import_bindings;
};

// Parse the complete Pyrope source closure through the persistent Tier-A cache.
// `var` already contains any explicit ln: imports; source units are appended in
// the same seed/import order as a cold parse. Returns the number of appended source file
// units (derived lambdas do not exist until upass).
size_t compile_cache_parse_sources(Options& opts, Result& res, Eprp_var& var, const std::vector<std::string>& seed_files,
                                   std::vector<Compile_source>* deferred);

// Materialize the current hermetic Tier-A generation only when a lower tier
// actually needs LNAST bodies.  An all-clean Tier-B hit must not deserialize
// and re-hash the complete source forest merely to return a cached LGraph.
void compile_cache_materialize_sources(Result& res, Eprp_var& var, const std::vector<Compile_source>& sources);

enum class Graph_restore { miss, partial, complete, sim_artifacts };

// A partial restore supplies the complete mixed forest for live lowering.
// `top`: the compile's --top (empty or "-auto-top": none), which bounds the
// hidden valid ports the same way tolg solves them.
Graph_restore compile_cache_restore_graphs(Result& res, Eprp_var& var, const std::string& lib_path,
                                           const std::vector<Compile_source>* deferred, std::string_view top = {},
                                           bool retain_lnasts = false, const std::function<bool()>& reuse_duts = {});
// After a warning-carrying partial restore runs the full pipeline live, replace
// clean definitions with their validated cached final bodies. This retains the
// live diagnostic stream while keeping unchanged graph presentation H5-exact.
//
// The overlay is an EXACTNESS step, never a correctness one: the live pipeline
// has already produced a complete, validated result for every graph. So the
// outcome is three-valued, and only one of the three may fail the compile.
enum class Overlay_status {
  ok,        // every requested body was transplanted (or none was requested)
  declined,  // refused BEFORE the destination library was touched -- the live
             // result stands; unchanged graphs are simply re-derived, not
             // cache-exact. Cosmetic: warn, keep exit status successful.
  damaged    // failed AFTER the destination bodies were deleted -- the library
             // is mid-transplant and no longer holds a complete design. Fatal.
};
Overlay_status compile_cache_overlay_clean_graphs(Result& res, Eprp_var& var, const std::string& lib_path);
// All-clean, lg-only fast path: validate the immutable cached library by its
// published file inventory and reuse/materialize it. A graph consumer can
// request this design's bodies, excluding other designs in a shared library.
bool compile_cache_restore_lg_artifact(Result& res, const std::string& lib_path, Eprp_var* design = nullptr);
// Reuse the explicitly recorded DUTs when this compile closure and sim options match.
std::string compile_cache_sim_artifact_key(const Options& opts, const Result& res, std::string_view test_selector);
std::optional<std::vector<livehd::sim::Dut>> compile_cache_restore_sim_artifact(std::string_view key, Result& res,
                                                                             const std::string& simdir);
void compile_cache_store_sim_artifact(std::string_view key, const Result& res, const std::string& simdir,
                                      const std::vector<std::string>& files);
void compile_cache_store_graphs(Options& opts, Result& res, const Eprp_var& var, const std::string& lib_path);
// F6 ghost-def elimination, MANIFEST-scoped: delete stored graphs that this
// compile's own units used to define but no longer do (renamed/removed
// entities). Modules owned by units outside this compile are never touched —
// a shared emit lg: dir legitimately accumulates them across compiles.
void compile_cache_prune_graphs(const Eprp_var& var, const Result& res, const std::string& lib_path);

// The graph library's ownership record (`<lib_path>/lhd_owners.json`): per
// design (its seed files and inputs), the modules it held live at its last save
// into that library and its roots among them. Load (after the parse filled
// compile_cache_prior_units) makes every recorded module a prior unit and every
// other design's roots res.lg_foreign_claims, which the prune never deletes
// (nor anything a surviving module instantiates). Save writes the
// library and this design's record together, so a compile that fails in a later
// emit still leaves the record matching what the library holds, and drops the
// records another spelling of this design or a vanished design left. With no
// design loaded (res.lg_owner_design empty) save is a plain library save.
void lg_owners_load(const Options& opts, Result& res, const std::string& lib_path);
void lg_owners_save(const Result& res, const Eprp_var& var, const std::string& lib_path);

}  // namespace lhd
