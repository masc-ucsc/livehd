// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "file_output.hpp"
#include "hhds/graph.hpp"
#include "hhds/index.hpp"
#include "hhds/sourcemap_emit.hpp"

// A graph name is normally `file.entity`, but a path-qualified Pyrope import
// can make it `../dir/file.entity`.  Graph IDENTITY retains that full spelling
// (the emitted Verilog module name comes from flat_module_name, which already
// reduces it); the filesystem basename is `livehd::unit_file_stem` (core/
// file_name.hpp) — the ONE long-name policy shared by every per-unit emitter
// and by the lhd emit driver that lists, checks and concatenates their output.

class Cgen_verilog {
private:
  std::string_view  odir;
  const bool        srcmap;  // emit an ECMA-426 .map sidecar
  bool              structural_wiring_ = false;

  // Re-keyed onto hhds::Class_index — the migration moved cgen off
  // Lgraph::Node_pin::Compact_class / Node::Compact_class.
  using pin_key_t  = hhds::Class_index;
  using node_key_t = hhds::Class_index;

  struct Loop_pin_key {
    node_key_t    site;
    uint64_t      ordinal = 0;
    hhds::Port_id port    = 0;

    bool operator==(const Loop_pin_key&) const = default;

    template <typename H>
    friend H AbslHashValue(H h, const Loop_pin_key& key) {
      return H::combine(std::move(h), key.site, key.ordinal, key.port);
    }
  };

  struct Loop_occurrence_key {
    node_key_t site;
    uint64_t   ordinal = 0;

    bool operator==(const Loop_occurrence_key&) const = default;

    template <typename H>
    friend H AbslHashValue(H h, const Loop_occurrence_key& key) {
      return H::combine(std::move(h), key.site, key.ordinal);
    }
  };

  struct Expr {
    Expr(std::string_view v, bool n) : var(v), needs_parenthesis(n) {}
    std::string var;
    bool        needs_parenthesis;
  };

  absl::flat_hash_map<pin_key_t, Expr>                  pin2expr;
  absl::flat_hash_map<pin_key_t, std::string>           pin2var;
  // Which pin2var entries were DECLARED unsigned. The pin's own signed hint is
  // not the answer: add_to_pin2var's callers override it (a Get_mask declares
  // its operand signed so the implicit widening sign-extends), so a consumer
  // that needs to know how the net will re-read has to ask what was declared.
  absl::flat_hash_set<pin_key_t>                        pin2var_unsigned_;
  // Print each release pair (attrs::drive_port) as ONE port: `output q` driven with `mask[i] ? value[i] : 1'bz`, `input a`
  // whose mask is `a[i] !== 1'bz`, or one `inout`. The other ports of the pair become internal variables. Set for a
  // module nothing instantiates.
  bool pads_ = false;
  struct Pad {
    std::string port;   // the printed port
    std::string value;  // the variables of the output side
    std::string drive;
    int32_t bits = 1;
    hhds::Pin_class drive_sink{};  // the module's output pin of the mask
  };
  std::vector<Pad> pad_outputs_;
  // Width each graph-IO port was declared with (create_module_io); decl_bits_of
  // falls back to it for IO pins that carry no `bits` attr.
  absl::flat_hash_map<pin_key_t, int32_t>               io_decl_bits_;
  absl::flat_hash_map<node_key_t, std::string>          mux2vector;
  absl::flat_hash_map<std::string, int>                 declared_name_counts;
  // Chosen instance name per Sub node, computed once (in reserve_instance_names)
  // and de-collided, so every emit site renders the same name. An ANONYMOUS Sub
  // (no `name` attr -- e.g. a re-partition wrapper left transparent so hier names
  // are preserved) is named `__flat___<module>` (graph_util::
  // transparent_instance_prefix, so logical_hier_name keeps it transparent on
  // reload); a named Sub keeps its name.
  absl::flat_hash_map<node_key_t, std::string>          sub_instance_names_;
  // Memory-wrapper instance identifiers are emission-only and need not expose
  // the source aggregate path. Keep them simple (no escaped `foo.bar` token):
  // yosys-slang's hierarchy specialization embeds instance names into RTLIL
  // module identifiers, where an embedded escaped-id terminator is illegal.
  absl::flat_hash_map<node_key_t, std::string>          memory_instance_names_;
  // Private realization state for native compact Sub loops. These maps are
  // emission-only: the source graph retains one Subnode_group and its literal
  // carry self-edges throughout code generation.
  absl::flat_hash_map<Loop_occurrence_key, std::string> loop_instance_names_;
  absl::flat_hash_map<Loop_pin_key, std::string>        loop_output_vars_;
  // Occurrence outputs whose callee decl is UNSIGNED. Kept beside the name so
  // the class-pin binding below can seed pin2var_unsigned_ from the same
  // authority the `wire`/`wire signed` decision used -- reading the class pin's
  // own hint there would be a second authority that can disagree.
  absl::flat_hash_set<Loop_pin_key>                     loop_output_unsigned_;
  absl::flat_hash_map<Loop_pin_key, std::string>        loop_input_exprs_;
  // Clock_cell output -> private enable-latch variable. The output itself is a
  // wire in pin2var; the latch implements glitch-free gating in emitted RTL.
  absl::flat_hash_map<node_key_t, std::string>          clock_latch_vars_;

  // Per-module set of cgen_memory_* wrapper module names already emitted into
  // the current file (whether `include`d or generated inline), so two memories
  // of the same shape do not re-define the module. Generated inline wrappers
  // also carry compilation-unit guards because separate module files can be
  // concatenated into one hierarchy.
  absl::flat_hash_set<std::string> mem_wrappers_emitted_;

  std::atomic<int>                               nrunning;
  inline static std::mutex                       lgs_mutex;  // setup of static reserved_keyword
  inline static absl::flat_hash_set<std::string> reserved_keyword;

  // Internal graph identity is the hierarchical, always-unique `file.entity`
  // (top_module_name); Verilog needs a FLAT, legal module name. This map (built
  // once by the driver over the co-emitted graph set) resolves a `file.entity`
  // to its flat name: the bare `entity` when unique across the set, else the
  // sanitized `file_entity`. Shared (non-owning) so a module header and every
  // sub-instance reference agree. nullptr => flat_module_name falls back to the
  // bare entity (single-module / external-reference case).
  const absl::flat_hash_map<std::string, std::string>* flat_names_ = nullptr;

  // Helper: name for a wire, preferring user-assigned name; falls back to a
  // synthesised name from node + port_id. Graph-IO pins resolve to their
  // declared name from GraphIO.
  static std::string pin_wire_name(const hhds::Pin_class& pin);
  std::string        get_wire_or_const(const hhds::Pin_class& dpin) const;
  std::string        get_wire_or_const(const hhds::Pin_class& dpin, int width, bool unsign) const;
  static std::string get_scaped_name(std::string_view name);
  // Flat Verilog module name for an internal `file.entity` graph name (see
  // flat_names_). Not yet scaped — the caller still runs get_scaped_name.
  std::string        flat_module_name(std::string_view full) const;
  static std::string get_append_to_name(std::string_view name, std::string_view ext);
  std::string        get_unique_decl_name(std::string_view name);
  std::string        get_expression(const hhds::Pin_class& dpin);
  std::string        add_expression(std::string_view txt_seq, std::string_view txt_op, const hhds::Pin_class& dpin);

  // Resolve the "driver of this sink pin": walk inp_edges and return the
  // first edge's driver. Returns an invalid Pin_class if not connected.
  static hhds::Pin_class get_driver(const hhds::Pin_class& sink);

  // Sink pin lookup by name (e.g. "a", "din", "clock_pin"). Uses Ntype to
  // translate sink names to port_ids and find_or-not-create lookup on the
  // shadow.
  static hhds::Pin_class find_sink_pin(const hhds::Node_class& node, std::string_view name);

  // Is an SRA's left operand arithmetically signed (sign-filling shift)? True if
  // the pin carries the signed hint, or it is itself a (recursively signed) SRA
  // result. SRA is the only right-shift cell, so it preserves its operand's
  // signedness. Some lowering paths can insert a representation-only wrapper
  // between chained shifts; recurse through SRA so the arithmetic intent is
  // preserved even when the immediate pin hint is not authoritative.
  static bool    operand_reads_signed(const hhds::Pin_class& dpin);
  // Is `dpin`'s emitted net DECLARED unsigned (`wire [W-1:0]`, no `signed`)?
  // Only a declared net qualifies: the caller widens it with a concatenation,
  // which self-determines its operand, and that is exact only for text that
  // already carries its full declared width.
  bool           declared_unsigned_net(const hhds::Pin_class& dpin) const;
  // Read `dpin` as the SIGNED value the LGraph holds. Verilog turns a whole
  // expression unsigned as soon as one operand is an unsigned net (1800
  // §11.8.1), which makes a signed sibling zero-extend; and a bare
  // `$signed(net)` on an unsigned net reinterprets its msb as a sign. Prepend
  // a zero bit for an unsigned net so its non-negative value survives both.
  std::string    signed_operand(const hhds::Pin_class& dpin, std::string_view expr) const;
  // The text of an inlined operand evaluated at its graph width. A size cast
  // keeps the sign of the text, so a value that the graph holds as unsigned
  // needs `$unsigned` too (`8'(a + b)` of two signed nets reads 200 as -56).
  static std::string sized_value(const hhds::Pin_class& dpin, std::string_view expr);
  // Does `node` mix a signed-reading operand with a declared-unsigned net? Only
  // then does signed_operand() have to be applied; an all-unsigned expression is
  // already exact and the extra concat would just obscure the emitted text.
  bool           mixes_operand_signs(const hhds::Node_class& node) const;
  // Width the net for `dpin` was DECLARED with (see add_to_pin2var); 0 when
  // there is no net (constant / invalid pin) and 1 when it is a scalar `reg`
  // that cannot legally be indexed.
  int32_t decl_bits_of(const hhds::Pin_class& dpin) const;

  std::string        build_simple_expr(std::shared_ptr<File_output> fout, const hhds::Node_class& node);
  void               process_flop(std::shared_ptr<File_output> fout, const hhds::Node_class& node);
  void               process_latch(std::shared_ptr<File_output> fout, const hhds::Node_class& node);
  // Generate a cgen_memory_[multiclock_]<R>rd_<W>wr module body for a (R,W,clock)
  // shape that tech/rtl does not ship, mirroring the static wrapper templates.
  // `wr_clock_of` has, for each write port of a multiclock one, the first write
  // port with the same clock.
  static std::string gen_mem_wrapper(const std::string& mod_name, int n_rd, const std::vector<int>& wr_clock_of, bool single_clock, bool no_collision_bypass,
                                     bool lane_bounds = false);
  void               process_memory(std::shared_ptr<File_output> fout, const hhds::Node_class& node);
  void               process_mux(std::shared_ptr<File_output> fout, const hhds::Node_class& node);
  void               process_hotmux(std::shared_ptr<File_output> fout, const hhds::Node_class& node);
  void               process_simple_node(std::shared_ptr<File_output> fout, const hhds::Node_class& node);

  // Pre-reserve every Sub/Memory instance name into declared_name_counts
  // BEFORE create_locals runs. Instance names (default_instance_name) are
  // textually emitted later by create_memories/create_subs and never flow
  // through get_unique_decl_name themselves, so without this reservation an
  // anonymous wire's synthesized fallback name (instance_name + "_" + port_id,
  // see node_util.hpp wire_name()) can collide with an unrelated instance that
  // happens to carry that exact name (e.g. a Chisel-style anonymous net
  // `_foo_io_out` falling back to "foo_2", colliding with a sibling instance
  // literally named "foo_2") — an invalid Verilog redefinition.
  void        reserve_instance_names(hhds::Graph* graph);
  // The emit-time instance name for a Sub node (cached in sub_instance_names_,
  // computed on first call, so it can be called for its reserving side effect).
  // Named Sub keeps its name; an anonymous Sub becomes `__flat___<module>`, de-collided
  // against every already-chosen name.
  std::string sub_instance_name(const hhds::Node_class& node);
  std::string memory_instance_name(const hhds::Node_class& node);
  std::string loop_instance_name(const hhds::Node_class& node, const hhds::Subnode_occurrence& occurrence);

  void        create_module_io(std::shared_ptr<File_output> fout, hhds::Graph* graph);
  void declare_pads(const std::shared_ptr<File_output>& fout, hhds::Graph* graph);
  void create_pads(const std::shared_ptr<File_output>& fout);
  void        create_memories(std::shared_ptr<File_output> fout, hhds::Graph* graph);
  void        create_subs(std::shared_ptr<File_output> fout, hhds::Graph* graph);
  void        create_clock_cells(std::shared_ptr<File_output> fout, hhds::Graph* graph);
  void        create_combinational(std::shared_ptr<File_output> fout, hhds::Graph* graph);
  void        create_outputs(std::shared_ptr<File_output> fout, hhds::Graph* graph);
  static bool structural_wiring_graph(hhds::Graph* graph);
  static std::optional<int64_t> structural_shift_amount(const hhds::Node_class& node);
  std::string structural_bit(const hhds::Pin_class& pin, int64_t bit) const;
  std::string structural_range(const hhds::Pin_class& pin, int width, int64_t low = 0, bool sized_hex = false) const;
  void        create_structural_wiring(std::shared_ptr<File_output> fout, hhds::Graph* graph);
  void        create_registers(std::shared_ptr<File_output> fout, hhds::Graph* graph);

  void add_to_pin2var(std::shared_ptr<File_output> fout, const hhds::Pin_class& dpin, std::string_view name, bool out_unsigned);
  void create_locals(std::shared_ptr<File_output> fout, hhds::Graph* graph);

  // ── ECMA-426 egress ──────────────────────────────────────────
  // One Segment per emitted statement whose node carries a SourceId: the
  // generated position is the line the statement is about to land on.
  // Resolution to file/line:col happens in hhds::sourcemap::to_json at write
  // time. note_src is a no-op unless `srcmap` is set.
  std::vector<hhds::sourcemap::Segment> map_segments_;
  void                                  note_src(const std::shared_ptr<File_output>& fout, const hhds::Node_class& node);
  void write_srcmap(const std::shared_ptr<File_output>& fout, const std::string& filename, const hhds::Source_locator& sl);

  // Module-level anchor (a graph io node, stamped by tolg with the
  // `mod`/`comb` declaration's SourceId): structural lines with no cell of
  // their own — module header, ports, always_comb begin/end, endmodule — map
  // to the unit's declaration instead of staying unmapped.
  hhds::Node_class module_anchor_;
  void             note_module(const std::shared_ptr<File_output>& fout);

public:
  struct Declarations {
    absl::flat_hash_map<hhds::Class_index, std::string> instances, wires;
  };
  // Identifiers as emitted, including collisions and early sink declarations.
  static Declarations declarations(hhds::Graph* graph);
  static std::string output_filename(std::string_view name);
  std::string do_from_graph(const std::shared_ptr<hhds::Graph>& graph);

  Cgen_verilog(std::string_view _odir, bool _srcmap = false, const absl::flat_hash_map<std::string, std::string>* _flat_names = nullptr, bool _pads = false);
};
