// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// LiveHD-side per-node / per-pin attribute tags backed by HHDS flat_storage.
//
// These replace the dense side maps that used to live on
// `Lgraph_attributes` (node_pin_offset_map, node_pin_name_map, etc.). The
// idea (per the HHDS migration plan) is that LiveHD passes carry their
// per-node / per-pin payload as HHDS attributes attached to
// hhds::Node_class / hhds::Pin_class, instead of through a parallel LiveHD
// data structure keyed on Index_id.
//
// Existing built-in HHDS attributes used by LiveHD:
//   - hhds::attrs::name (std::string) → node instance name (replaces
//     Node_name_map).
//
// All tags below are registered at static-init time in graph/cell.cpp's
// init block, mirroring the lnast/lnast.cpp pattern (avoids a registry
// race on first lazy registration).

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "ann_place.hpp"
#include "hhds/attr.hpp"

namespace livehd::attrs {
// Resolved source hints, retained independently of temporary numeric colors.
struct synth_policy_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr synth_policy_t synth_policy{};

// Where an attribute legitimately lives — used by the graph_util pin setters to
// assert (and, for `node`, statically reject) the wrong pin role at the call
// site. The per-pin attr key folds the driver/sink bit (hhds Pin_class::attr
// masks Pid 0x2), so a same-port driver and sink SHARE a slot; stamping the
// wrong role then silently aliases the other's value. Classifying each attr lets
// the setters catch that:
//   node        - per node; never set through a pin setter (compile error if so)
//   driver_pin  - per DRIVER pin (the signal source): bits, signed, … (assert is_driver)
//   edge        - shared driver<->sink across the net (the wire name); read on
//                 either end via the shared slot, so no driver/sink restriction
//   any_pin     - any pin, no driver/sink restriction (IO-port offsets, mixed)
// Pin role an attribute may legally be stamped on.
//
// There is deliberately NO `sink`: attributes are forbidden on sink pins. The
// per-pin attr key folds the driver/sink bit (hhds graph.hpp Pin_class::attr
// masks Pid 0x2), so a same-port driver and sink SHARE one slot and a sink
// stamp silently aliases the driver's value. `driver_pin` is the signal-source
// role (bits, signed, delay); `edge` and `any_pin` are the genuinely
// role-neutral ones (a shared wire name, IO offsets); `node` must not reach a
// pin setter at all. Adding a `sink` enumerator back would reintroduce the
// aliasing this classification exists to prevent.
enum class Attr_kind { node, driver_pin, edge, any_pin };

// Per-pin bitwidth (driver pin), plain int32; storage uses uint32_t
// for the flat_storage value to avoid signed-int hashmap key issues.
//
// Sparse on purpose: only driver pins carry a width, and a dense store pays a slot for every pin (measured on
// a 668k-cell netlist: 25 MB dense, 20 MB sparse). The per-NODE integers below (color, synth_region_id, the
// shared-text ids) are dense: nearly every node has one, a dense store costs one value per node, and zero is
// "none" for all of them, which is the dense layout's absent state.
struct bits_t {
  using value_type = int32_t;
  using storage = hhds::flat_storage;
};
inline constexpr bits_t bits{};

// Per-pin offset (used by Get_mask / Set_mask / Sext-style ops).
// Replaces Lgraph_attributes::node_pin_offset_map.
struct pin_offset_t {
  using value_type = int32_t;
  using storage = hhds::flat_storage;
};
inline constexpr pin_offset_t pin_offset{};

// Per-pin wire name override. Replaces Lgraph_attributes::node_pin_name_map.
// The reverse map (Node_pin_name_rmap) is *derived* — if a pass needs
// "find pin by name", it walks all pins or maintains its own side index.
struct pin_name_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr pin_name_t pin_name{};

// On the output of a cell that took the place of one the mapper made: the name of that one. The net computes what it did, so the
// next run finds it there when it compares its own mapping with the last.
struct mapped_net_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr mapped_net_t mapped_net{};

// Per-pin delay (combinational delay annotation, float seconds).
// Replaces Lgraph_attributes::node_pin_delay_map.
struct pin_delay_t {
  using value_type = float;
  using storage = hhds::flat_storage;
};
inline constexpr pin_delay_t pin_delay{};

// Arrivals depend on the instance's input timing and output load.
struct hier_pin_delay_t {
  using value_type = float;
  using storage = hhds::hier_storage;
};
inline constexpr hier_pin_delay_t hier_pin_delay{};

// Per-pin "is signed" marker (present = signed, absent = unsigned). A
// PRESENCE-ONLY attribute: hhds::flag stores one bit per pin and there is no
// value to read back. Callers should use graph_util::set_sign/set_unsign
// instead of touching this attr directly.
struct pin_signed_t {
  using value_type = hhds::flag;
  using storage = hhds::flat_storage;
};
inline constexpr pin_signed_t pin_signed{};

// Per-node color (small int taint used by pass/label and pass diagnostics).
// Replaces Lgraph_attributes::node_color_map.
struct color_t {
  using value_type = int32_t;
  using storage = hhds::flat_storage;
  using layout = hhds::dense_layout;
};
inline constexpr color_t color{};

// STA criticality is independent of synthesis partition colors. Per-definition
// membership is the union over timed occurrences. sta stores per-clock timing
// evidence as JSON; on the graph input node it stores the analysis descriptor.
struct critical_t {
  using value_type = hhds::flag;
  using storage = hhds::flat_storage;
};
inline constexpr critical_t critical{};
// Physical routing exclusion, independent of synthesis optimization policy.
// On a graph input or Sub instance it applies to that occurrence's contents;
// on a mapped cell it excludes every incident net from pre-routing.
struct preroute_exclude_t {
  using value_type = hhds::flag;
  using storage = hhds::flat_storage;
};
inline constexpr preroute_exclude_t preroute_exclude{};
// Net-level exclusion on its driver, including aliases without a physical cell.
struct preroute_net_exclude_t {
  using value_type = hhds::flag;
  using storage = hhds::flat_storage;
};
inline constexpr preroute_net_exclude_t preroute_net_exclude{};
struct sta_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr sta_t sta{};

// Semantic signal roles survive mapping even when synchronous reset is folded
// into a register's data cone. Bits may combine when equivalent nets merge.
inline constexpr uint8_t signal_clock = 1, signal_reset = 2;
struct signal_roles_t {
  using value_type = uint8_t;
  using storage = hhds::flat_storage;
};
inline constexpr signal_roles_t signal_roles{};

// Region identity carried by a pass.abc mapped body. ABC synthesizes one
// module per (definition, color); keeping the module name on the graph input
// lets a later whole-design OpenTimer flatten recover that partition identity
// without parsing generated instance names.
struct synth_region_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr synth_region_t synth_region{};

// Compact invocation-local key for synth_region. Stored once on each mapped
// region graph input; physical hierarchy flattening copies the integer to its
// transient nodes so OpenTimer can aggregate without duplicating the region
// name string on every mapped cell.
struct synth_region_id_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
  using layout = hhds::dense_layout;
};
inline constexpr synth_region_id_t synth_region_id{};

// Synthesis-color provenance on mapped nodes. Flattening scopes this key by
// instance path, so reused definitions do not attract unrelated replicas.
//
// A group is one text shared by many nodes, so a node holds only a small id (1-based; 0 is absent) and the
// graph holds each text once, in the `_names` table on its input node. graph/shared_text.hpp
// (graph_util::Color_group) reads and writes the pair; nothing else touches these two tags. An id means
// something only inside its own graph: a copy to another graph goes through the text.
struct synth_color_group_id_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
  using layout = hhds::dense_layout;
};
inline constexpr synth_color_group_id_t synth_color_group_id{};
struct synth_color_group_names_t {
  using value_type = std::vector<std::string>;
  using storage = hhds::flat_storage;
};
inline constexpr synth_color_group_names_t synth_color_group_names{};

// Present on a mapped-region node when this pass.abc invocation rebuilt the
// region; absent means the node came from the incremental cache.  This is a
// marker rather than a bool because flat_storage reserves the zero value as
// "attribute absent".  synth_region distinguishes an intentional resynth=0
// from a graph that did not come from pass.abc.
struct resynth_t {
  struct value_type {
    uint8_t marker = 1;
  };
  using storage = hhds::flat_storage;
};
inline constexpr resynth_t resynth{};

// A native CTS distribution buffer. Functional clock gates and inserted data
// delay cells retain their own identities when the tree is stripped for replanning.
struct pcrs_clock_buffer_t {
  struct value_type {
    uint8_t marker = 1;
  };
  using storage = hhds::flat_storage;
};
inline constexpr pcrs_clock_buffer_t pcrs_clock_buffer{};
struct pcrs_clock_driver_t {
  using value_type = uint8_t;
  using storage = hhds::flat_storage;
};
inline constexpr pcrs_clock_driver_t pcrs_clock_driver{};
// Marker on exact native logic that pass.abc retained because it belongs to a
// combinational-cycle remainder. OpenTimer consumes this structurally: the
// node remains in the emitted netlist, while STA cuts a documented boundary at
// its output instead of mistaking And/Or for ordinary packed-bit wiring.
struct native_comb_boundary_t {
  struct value_type {
    uint8_t marker = 1;
  };
  using storage = hhds::flat_storage;
};
inline constexpr native_comb_boundary_t native_comb_boundary{};

// Marker on a Liberty cell the DESIGN instantiates by name (an RTL `<cell> u0 (...)` or a body-less library cell
// copied through mapping), as opposed to a cell a mapper chose. SDC constraints and floorplans name these instances
// and their pins (`create_generated_clock ... [get_pins u/clk_buf/Y]`), so a remapper keeps them as opaque
// instances with their names: pass.abc's mapped-region import (placement IO resynthesis, boundary refinement)
// cuts at them instead of absorbing them as ordinary gates.
struct user_cell_t {
  struct value_type {
    uint8_t marker = 1;
  };
  using storage = hhds::flat_storage;
};
inline constexpr user_cell_t user_cell{};

// On the input node of a mapped top: synthesis chose its buffers and inverter pairs against the timing of the whole design.
// The placement keeps them. Without the marker they only bound the fanout, and it plans new ones from the positions.
struct timed_buffers_t {
  struct value_type {
    uint8_t marker = 1;
  };
  using storage = hhds::flat_storage;
};
inline constexpr timed_buffers_t timed_buffers{};

// The buffer trees that a mapped netlist does not hold yet (pass/timing/tree_plan.hpp). Every timing of the netlist has these trees until
// somebody plans them again or builds them.
// On the input node of the top: the netlist has such a plan. Without the marker every timing plans the trees anew.
struct trees_planned_t {
  struct value_type {
    uint8_t marker = 1;
  };
  using storage = hhds::flat_storage;
};
inline constexpr trees_planned_t trees_planned{};
// On a driver, by bit: what was decided about its tree (timing::fast::Tree_choice). Without it the tree is as the fanout cap has it.
struct planned_tree_t {
  struct Choice {
    uint8_t root = 0, width = 0;
    float spare_ps = 0;
  };
  using value_type = std::vector<Choice>;
  using storage = hhds::flat_storage;
};
inline constexpr planned_tree_t planned_tree{};
// On a load: it stays on the driver, not behind the tree.
struct tree_direct_t {
  using value_type = hhds::flag;
  using storage = hhds::flat_storage;
};
inline constexpr tree_direct_t tree_direct{};

// On a repeater, a buffer in a wire that is long because a macro or a port of the design is at one end of it
// (pass/tmap/design_repeaters.hpp): the metal in front of its input and behind its output, in um. Without places nothing else
// tells the timer that the cells of such a chain share one wire.
struct wire_span_t {
  struct value_type {
    float front_um = 0;
    float behind_um = 0;
  };
  using storage = hhds::flat_storage;
};
inline constexpr wire_span_t wire_span{};

// Per-node place annotation (ArchFP / physical-design floorplan rectangle).
// Replaces Lgraph_attributes::node_place_map.
struct place_t {
  using value_type = Ann_place;
  using storage = hhds::flat_storage;
};
inline constexpr place_t place{};
struct placement_rc_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr placement_rc_t placement_rc{};
// Persistent physical block ownership, including cells introduced by ECOs. Stored like the color group:
// an id per node and the texts once per graph (graph_util::Placement_block in graph/shared_text.hpp).
struct placement_block_id_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
  using layout = hhds::dense_layout;
};
inline constexpr placement_block_id_t placement_block_id{};
struct placement_block_names_t {
  using value_type = std::vector<std::string>;
  using storage = hhds::flat_storage;
};
inline constexpr placement_block_names_t placement_block_names{};

// Input terminals explicitly absent from an imported physical netlist. This
// preserves open connections without inventing tie cells. Timing may accept
// only these named inputs, and only while the graph still leaves them open.
struct physical_open_inputs_t {
  using value_type = std::vector<std::string>;
  using storage = hhds::flat_storage;
};
inline constexpr physical_open_inputs_t physical_open_inputs{};

// Committed signal-route payload, keyed by its driver pin. The fixed-width
// records hold DBU geometry and indexes into the companion string table;
// inou/lefdef/route_store owns the versioned encoding. Trial/search data never
// belongs here. Rebuilding connectivity invalidates these two tags.
struct route_records_v1_t {
  using value_type = std::vector<std::array<int64_t, 6>>;
  using storage = hhds::flat_storage;
  using layout = hhds::dense_layout;
};
inline constexpr route_records_v1_t route_records_v1{};
struct route_strings_v1_t {
  using value_type = std::vector<std::string>;
  using storage = hhds::flat_storage;
};
inline constexpr route_strings_v1_t route_strings_v1{};

struct pin_place_t {
  using value_type = Ann_place;
  using storage = hhds::flat_storage;
};
inline constexpr pin_place_t pin_place{};
struct place_weight_t {
  using value_type = double;
  using storage = hhds::flat_storage;
};
inline constexpr place_weight_t place_weight{};

// Per-hierarchical-instance color (pass/color "hier" storage mode). Unlike
// the flat `color` above (one value per node-in-a-def), this is keyed per
// instance, so two instances of the same module def can carry different ids.
// Readers prefer this when present and fall back to the flat color otherwise
// (graph_util::node_color_of). Virtual-flat synthesis coloring writes these
// overrides when projecting regions back onto shared module definitions.
struct hier_color_t {
  using value_type = int32_t;
  using storage = hhds::hier_storage;
};
inline constexpr hier_color_t hier_color{};

// Graph-level active coloring descriptor (serialized JSON, one per top graph)
// produced by pass/color and consumed by pass/partition. Stored on the
// Graph's own Attr_host under a sentinel key (graph_util::coloring_info_key),
// so it persists inside the graph_library with the body.
struct coloring_info_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr coloring_info_t coloring_info{};

// On a decomposed def's wrapper: the nested synthesis groups as JSON [[child_region, parent_region], ...], deepest
// first. pass/partition/nest_regions.hpp moves each child region into its parent region's module and clears it.
struct region_nesting_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr region_nesting_t region_nesting{};

// Serialized simulation-only initialization program (core/sim_program.hpp),
// stored on the module input node. It has no circuit-net references.
struct simulation_init_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr simulation_init_t simulation_init{};

// newline-separated, sorted names of the hidden `<entry>__valid`
// INPUTS tolg minted on this module (the valid that crosses a call port),
// stored on the module input node. A simulation whose top is this module ties
// them to 1 (its testbench drives valid values); a declared port is never one,
// whatever its spelling.
struct valid_port_inputs_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr valid_port_inputs_t valid_port_inputs{};

// Newline-separated, sorted names of callee definitions whose bodies
// pass.legalize dissolved into this graph while repairing a false hierarchy
// loop, or whose bodies pass.memport read to prove its shared memory ports.
// The compile cache reads the attribute back from the serialized graph
// instead of trusting its JSON inventory: a body-only edit to one of these
// callees must invalidate the caller even though the callee's GraphIO did not
// change.
struct legalize_inlined_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr legalize_inlined_t legalize_inlined{};

// On a definition's input node: the combinational output -> input port reach
// of the body lnast.tolg lowered (graph/port_reach.hpp, port_reach::stamp /
// port_reach::stamped). Recorded once, when tolg finishes the body, and it
// persists with it, so a caller's loop check reads the same summary whether
// this body was just lowered or restored, already optimized, from the compile
// cache (an optimization can drop a dependence the lowered body still has).
struct comb_reach_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr comb_reach_t comb_reach{};

// On a definition's input node: set when some value of the
// body lands after cycle 0 (a stage register, a pipe output, a call with a
// latency). Such a body follows its tokens -- in-flight tokens complete and
// every state register loads only under its token's valid -- so a conditional
// caller does not gate its clocks (latch_contract::gate_activation_clocks).
// Recorded by lnast.tolg when it finishes the body; persists with it.
struct stage_tokens_t {
  using value_type = uint8_t;
  using storage = hhds::flat_storage;
};
inline constexpr stage_tokens_t stage_tokens{};

// On a definition's input node: the outputs whose value passed a `stage` with
// register controls, or is computed from the valid of one, as "<pid>:<h|s> "
// words (`s`: the valid). Such a stage may hold its token, so a caller's time
// checker delays no condition to match these outputs. Absent => none. Recorded
// by lnast.tolg when it finishes the body.
struct held_outputs_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr held_outputs_t held_outputs{};

// Per-node / per-pin structural-correspondence id (pass/semdiff).
// Two corresponding nodes across a ref/impl pair share one id; a
// node with no counterpart gets 0. Stamped on the node AND its driver pin(s)
// with the same id so both node-target and pin-target `tool grep` work.
//
// SPARSE layout (the flat_storage default), *not* dense: a dense store reserves
// value_type{} (== 0) as the "absent" sentinel, but here 0 must be a real,
// greppable value (the unmatched marker `match=0`), so it stays sparse.
struct match_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr match_t match{};

// Per-node formal-verification status. SPARSE
// (like match) so 0 is a real value. `proven` marks an obligation (a user
// assert / assume / a built-in Hotmux one-hotness) that pass.formal discharged
// by SMT: cgen elides its runtime check, and pass.abc may exploit a proven
// assume as a don't-care. `runtime_check` marks an obligation deferred to
// runtime (Unknown / budget-exceeded / unreachable stateful refutation) so cgen
// keeps emitting the check. Values are small enums (see graph_util below).
struct proven_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr proven_t proven{};

struct runtime_check_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr runtime_check_t runtime_check{};

// On a Memory node: pass.bitwidth proved every port address inside [0, size)
// (any front end; see Bitwidth::check_mem_address). The proof is structural --
// a loop index range, a guard clamp -- and later optimization (aegraph) may
// restructure the cone it was made on without changing its meaning, so the
// verdict is recorded on the node and carried with it. Absence means "not yet
// proven"; the value is unused.
struct mem_address_proven_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr mem_address_proven_t mem_address_proven{};

// On a Memory node: the port addresses the front end found inside [0, size) from
// the ranges it derives, a declared port or register bound included
// (`i:Unsigned(max=159)`). A graph port keeps only its width, so pass.bitwidth
// cannot repeat that proof, and the driver of a top-level input is outside the
// design. The access is therefore legal but NOT mem_address_proven: a consumer
// keeps its out-of-range behavior. Bit p is memory port p; pass.bitwidth sets
// every bit once it has judged the other ports, since later passes may renumber
// them.
struct mem_address_declared_t {
  using value_type = uint64_t;
  using storage = hhds::flat_storage;
};
inline constexpr mem_address_declared_t mem_address_declared{};

// On a Rem node with a constant divisor b: the front end bounds the dividend by
// the ranges of the source, declared ones included, to [0, 2b). A hint, not a
// proof: pass.bitwidth turns the cell into compares and subtracts, as many as the
// range it derives itself asks for, once it has judged the memory addresses.
struct rem_wraps_once_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr rem_wraps_once_t rem_wraps_once{};

// A flop minted by pass.pcrs for a pipelined network (reset first). The low 16 bits are
// the 1-based pipeline level inside its (root, clock domain) tree; bit 16 says the
// cell's Q output is inverted, so a wire stand-in must invert. Every sink of
// the tree sits at the same level count, so the network only shifts in time:
// formal tools treat a tagged flop as a wire, and its depth is a timing choice,
// not part of the design's meaning. Absence means an ordinary state element.
struct pcrs_stage_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr pcrs_stage_t pcrs_stage{};

// On an arithmetic ware graph's input node: canonical specialization
// descriptor, including every port's width/sign and the section options.
// Synthesis preserves this boundary; STA/LEC may flatten the implementation.
struct ware_module_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr ware_module_t ware_module{};

// On a generated leaf only. Logical row and column in its enclosing occurrence.
// No physical units or placement constraints. Resizing preserves this identity.
struct ware_slot_t {
  using value_type = uint64_t;
  using storage = hhds::flat_storage;
};
inline constexpr ware_slot_t ware_slot{};

// On a specialized graph's input node: the original concrete definition.
// Survives cache/IR reload so a rebuilt base used through a retained clone
// does not become an accidental new root merely because its callers are warm.
struct specialization_origin_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr specialization_origin_t specialization_origin{};

// On a memory implementation graph's input node. Synthesis preserves this
// module boundary; consumers such as STA may explicitly flatten its body.
struct memory_module_t {
  using value_type = uint8_t;
  using storage = hhds::flat_storage;
};
inline constexpr memory_module_t memory_module{};

// A whole-array Memory node whose active-high `reset` condition is
// asynchronous. Memory's 16-pin ABI is full, so this reset-style bit lives on
// the node rather than being overloaded onto an unrelated config pin.
struct memory_async_reset_t {
  using value_type = uint8_t;
  using storage = hhds::flat_storage;
};
inline constexpr memory_async_reset_t memory_async_reset{};

// On a Memory node: the port spec its declaration promises (`ports`, `wensize`
// and `lat` of a Pyrope `reg` array). Text of graph_util::Memory_spec
// (graph/memory_view.hpp). pass/memport checks it on the specialized graph and
// `lhd tool memory` reports it. Absent => nothing was declared.
struct memory_spec_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr memory_spec_t memory_spec{};

// On a Memory node: the source location of every access, by port block (text of
// graph_util::Memory_port_sources). The node's own srcid is the declaration.
// Kept as text because port blocks are renumbered by the passes that merge
// ports, and only the srcid tag itself is remapped when a graph is copied.
struct memory_port_src_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr memory_port_src_t memory_port_src{};

// On the instance of a Memory lowered to registers (attrs::memory_module): the
// array it stands for (text of graph_util::Memory_shape). The registers of the
// body do not say it: an entry or bit nobody observes is dropped.
struct memory_shape_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr memory_shape_t memory_shape{};

// Reversible scalar-replacement provenance for expanded aggregates.
struct aggregate_origin_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr aggregate_origin_t aggregate_origin{};

#define LIVEHD_AGGREGATE_INT_ATTR(tag_name) \
  struct tag_name##_t {                     \
    using value_type = int32_t;             \
    using storage = hhds::flat_storage;     \
  };                                        \
  inline constexpr tag_name##_t tag_name {}

LIVEHD_AGGREGATE_INT_ATTR(aggregate_source_index);
LIVEHD_AGGREGATE_INT_ATTR(aggregate_lane_ordinal);
LIVEHD_AGGREGATE_INT_ATTR(aggregate_bit_offset);
LIVEHD_AGGREGATE_INT_ATTR(aggregate_bit_width);
LIVEHD_AGGREGATE_INT_ATTR(aggregate_extent);

// Packed register naming only (core/bus_name.hpp). The magnitude is the
// source index of bit zero. A negative value denotes an ascending range.
LIVEHD_AGGREGATE_INT_ATTR(packed_lsb);

#undef LIVEHD_AGGREGATE_INT_ATTR

// Per-node source provenance is hhds::attrs::srcid (one uint64 SourceId
// resolved through the graph's Source_locator) — the old livehd::attrs::loc
// (with its pos1=line-vs-byte mismatch) and livehd::attrs::source string pair
// were write-only and are gone.

// Per-node serialized LUT-table Dlop used by LUT cells.
// Replaces Lgraph_attributes::lut_map.
struct lut_t {
  using value_type = std::string;
  using storage = hhds::flat_storage;
};
inline constexpr lut_t lut{};

// Per-pin/node TIME interval annotation (cycles from the
// enclosing partition's inputs; the LG half of the pipe/mod time machinery).
// On a Sub node: the instance's pinned latency contribution (stage[N] pick
// or the callee's declared interval). Derived values are computed by the
// time checker.
struct time_range_t {
  struct value_type {
    int64_t min = 0;
    int64_t max = 0;
  };
  using storage = hhds::flat_storage;
};
inline constexpr time_range_t time_range{};

// On the pin of a graph input: the inclusive value range its integer type
// declares when that is narrower than the port's bits (`Unsigned(max=4)`). A proof
// about the design the user names quantifies over these values only.
struct declared_port_range_t {
  using value_type = time_range_t::value_type;
  using storage = hhds::flat_storage;
};
inline constexpr declared_port_range_t declared_port_range{};

// Release pair of a port, on the pin of the VALUE port (output sink pin, or input driver pin). `drive_port` is the port
// id of its companion, a port of the same direction and width: bit i of the value is released (high impedance) where
// bit i of the companion is 0, and is unknown there. `pad_port`, on an output only, is the port id of the input that
// reads the same bidirectional pin. See graph/release_pair.hpp.
struct drive_port_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr drive_port_t drive_port{};
struct pad_port_t {
  using value_type = uint32_t;
  using storage = hhds::flat_storage;
};
inline constexpr pad_port_t pad_port{};

// PENDING time check: an asserted interval (from an LNAST
// timecheck the discharge pass could not decide, or a mod output's declared
// landing cycle) attached to the checked value's pin. The time checker
// verifies computed ⊆ asserted and REMOVES the record (`.del()`); records
// still present after the checker are a compile error.
struct pending_time_t {
  struct value_type {
    int64_t min = 0;
    int64_t max = 0;
  };
  using storage = hhds::flat_storage;
};
inline constexpr pending_time_t pending_time{};

// Registration, pin-role checks, and rebuilds consume this same table. Raw
// copies skip physical routes (invalidated by rewiring) and graph-local text
// IDs and tables (translated through Shared_text). Hierarchical color requires
// occurrence context. The match entry describes its pin overload; it can also
// be attached to a node.
enum class Rebuild_group { always, names, colors, placement, analysis, policy, origin, matches, skip_raw };

#define LIVEHD_ATTR_REGISTRY(APPLY, X)               \
  APPLY(X, route_records_v1, driver_pin, skip_raw)   \
  APPLY(X, route_strings_v1, driver_pin, skip_raw)   \
  APPLY(X, placement_rc, node, placement)            \
  APPLY(X, placement_block_id, node, skip_raw)       \
  APPLY(X, placement_block_names, node, skip_raw)    \
  APPLY(X, physical_open_inputs, node, always)       \
  APPLY(X, pin_place, any_pin, placement)            \
  APPLY(X, place_weight, driver_pin, placement)      \
  APPLY(X, bits, driver_pin, always)                 \
  APPLY(X, pin_offset, any_pin, always)              \
  APPLY(X, pin_name, edge, names)                    \
  APPLY(X, mapped_net, driver_pin, always)           \
  APPLY(X, pin_delay, driver_pin, always)            \
  APPLY(X, hier_pin_delay, driver_pin, skip_raw)     \
  APPLY(X, signal_roles, driver_pin, always)         \
  APPLY(X, pin_signed, driver_pin, always)           \
  APPLY(X, color, node, colors)                      \
  APPLY(X, critical, node, analysis)                 \
  APPLY(X, preroute_exclude, node, always)           \
  APPLY(X, preroute_net_exclude, driver_pin, always) \
  APPLY(X, sta, node, analysis)                      \
  APPLY(X, synth_policy, node, policy)               \
  APPLY(X, synth_region, node, analysis)             \
  APPLY(X, synth_region_id, node, analysis)          \
  APPLY(X, synth_color_group_id, node, skip_raw)     \
  APPLY(X, synth_color_group_names, node, skip_raw)  \
  APPLY(X, resynth, node, always)                    \
  APPLY(X, pcrs_clock_driver, driver_pin, always)    \
  APPLY(X, pcrs_clock_buffer, node, always)          \
  APPLY(X, native_comb_boundary, node, always)       \
  APPLY(X, user_cell, node, always)                  \
  APPLY(X, timed_buffers, node, always)              \
  APPLY(X, wire_span, node, always)                  \
  APPLY(X, trees_planned, node, always)              \
  APPLY(X, planned_tree, driver_pin, always)         \
  APPLY(X, tree_direct, any_pin, always)             \
  APPLY(X, hier_color, node, always)                 \
  APPLY(X, coloring_info, node, analysis)            \
  APPLY(X, region_nesting, node, analysis)           \
  APPLY(X, simulation_init, node, always)            \
  APPLY(X, legalize_inlined, node, always)           \
  APPLY(X, comb_reach, node, analysis)               \
  APPLY(X, stage_tokens, node, always)               \
  APPLY(X, held_outputs, node, always)               \
  APPLY(X, match, driver_pin, matches)               \
  APPLY(X, proven, node, always)                     \
  APPLY(X, runtime_check, node, always)              \
  APPLY(X, mem_address_proven, node, always)         \
  APPLY(X, mem_address_declared, node, always)       \
  APPLY(X, rem_wraps_once, node, always)             \
  APPLY(X, pcrs_stage, node, always)                 \
  APPLY(X, ware_slot, node, always)                  \
  APPLY(X, ware_module, node, always)                \
  APPLY(X, specialization_origin, node, always)      \
  APPLY(X, memory_module, node, always)              \
  APPLY(X, memory_async_reset, node, always)         \
  APPLY(X, memory_spec, node, always)                \
  APPLY(X, memory_port_src, node, always)            \
  APPLY(X, memory_shape, node, always)               \
  APPLY(X, aggregate_origin, node, origin)           \
  APPLY(X, aggregate_source_index, node, always)     \
  APPLY(X, aggregate_lane_ordinal, node, always)     \
  APPLY(X, aggregate_bit_offset, node, always)       \
  APPLY(X, aggregate_bit_width, node, always)        \
  APPLY(X, packed_lsb, node, always)                 \
  APPLY(X, aggregate_extent, node, always)           \
  APPLY(X, place, node, placement)                   \
  APPLY(X, lut, node, always)                        \
  APPLY(X, time_range, any_pin, always)              \
  APPLY(X, pending_time, any_pin, always)            \
  APPLY(X, declared_port_range, driver_pin, always)  \
  APPLY(X, drive_port, any_pin, always)              \
  APPLY(X, pad_port, any_pin, always)                \
  APPLY(X, valid_port_inputs, node, always)

// Keep the tag-only view for registration and for callers enumerating tags.
#define LIVEHD_ATTR_TAG_ONLY(X, tag, role, group) X(tag)
#define LIVEHD_FOR_EACH_ATTR_TAG(X)               LIVEHD_ATTR_REGISTRY(LIVEHD_ATTR_TAG_ONLY, X)

template <typename Tag>
struct Attr_traits;

#define LIVEHD_ATTR_TRAITS(_, tag, role, group)           \
  template <>                                             \
  struct Attr_traits<tag##_t> {                           \
    static constexpr auto kind = Attr_kind::role;         \
    static constexpr auto rebuild = Rebuild_group::group; \
  };
LIVEHD_ATTR_REGISTRY(LIVEHD_ATTR_TRAITS, _)
#undef LIVEHD_ATTR_TRAITS

template <typename Tag>
inline constexpr Attr_kind attr_kind = Attr_traits<Tag>::kind;
template <typename Tag>
inline constexpr bool carry_on_rebuild = Attr_traits<Tag>::rebuild != Rebuild_group::skip_raw;

}  // namespace livehd::attrs

namespace hhds {}  // namespace hhds
