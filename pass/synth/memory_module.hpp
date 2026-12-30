// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "hhds/graph.hpp"

namespace livehd::synth {
// pass.abc.memory: how a Memory node is realized.
//   Never  (`false`) keep every memory a native instance.
//   Always (`true`)  lower every memory's RTL and map its body, whatever its
//                    size -- memory_max_bits is not consulted.
//   Auto   (`auto`, the default) fold only what a macro would never be: storage
//                    at or below memory_max_bits, or more ports than any SRAM
//                    offers (kAutoFoldPortsAbove).
//   Sram   (`sram`)  the synth.memory=sram flow: fold only a memory under memory_max_bits (the smallest
//                    macro) or one no generated macro can realize (sram_macro.hpp); every other
//                    memory stays native whatever its port count, for macro_memories to convert.
//   SramFit (`sram_fit`) `auto` with placement (lhd effective_memory_mode): like Sram, but a memory becomes a
//                    macro only in a shape an SRAM macro generator would produce -- at least memory_max_bits bits (lhd:
//                    more than 4096, a common flow default), at least kSramFitMinDepth entries
//                    and at most kSramFitMaxPorts ports (1rw / 1r1w); every other memory folds to flops.
enum class Memory_fold : uint8_t { Never = 0, Always = 1, Auto = 2, Sram = 3, SramFit = 4 };

inline constexpr uint64_t kSramFitMinDepth = 32;
inline constexpr uint64_t kSramFitMaxPorts = 2;

[[nodiscard]] constexpr bool generates_sram(Memory_fold mode) { return mode == Memory_fold::Sram || mode == Memory_fold::SramFit; }

// `auto` folds a memory with MORE than this many ports whatever its storage
// size: no SRAM compiler or standard-cell library offers such a macro, so
// flops + decode is the only realization it can have. A native instance would
// just push the same bit-blast onto whoever reads the netlist.
inline constexpr uint64_t kAutoFoldPortsAbove = 3;

// The `pass.abc.memory` spelling of a mode, and its inverse (nullopt = the
// value is not one of the three).
[[nodiscard]] constexpr std::string_view memory_fold_name(Memory_fold mode) {
  switch (mode) {
    case Memory_fold::Never  : return "false";
    case Memory_fold::Always : return "true";
    case Memory_fold::Auto   : return "auto";
    case Memory_fold::Sram   : return "sram";
    case Memory_fold::SramFit: return "sram_fit";
  }
  return "auto";
}

[[nodiscard]] constexpr std::optional<Memory_fold> parse_memory_fold(std::string_view v) {
  if (v == "auto") {
    return Memory_fold::Auto;
  }
  if (v == "sram") {
    return Memory_fold::Sram;
  }
  if (v == "sram_fit") {
    return Memory_fold::SramFit;
  }
  if (v == "false" || v == "0" || v == "off" || v == "no") {
    return Memory_fold::Never;
  }
  if (v == "true" || v == "1" || v == "on" || v == "yes") {
    return Memory_fold::Always;
  }
  return std::nullopt;
}

// One row of the memory table: what each memory became and why. `graph` is the
// owning module; `realization` is flops|native|inline-array; `reason` names the
// rule that decided it (a `synth.memory` pin, the pass-wide mode, or the
// `auto` size/port/clock predicates), so a reader can tell "kept native by
// size" from "kept native by contract" without the diagnostics stream.
struct Memory_row {
  std::string graph;
  std::string name;
  uint64_t bits = 0;  // element width
  uint64_t size = 0;  // entries
  uint64_t ports = 0;
  uint64_t clocks = 0;  // distinct write clocks
  std::string realization;
  std::string reason;
};

// Invoked only after the memory policy has selected flops, with the module name, the specialized
// memory the module holds and the source memory (its attributes). On success the caller owns the
// mapped body and we retain the native boundary until partition.
using Direct_memory = std::function<bool(std::string_view, const hhds::Node_class&, const hhds::Node_class&)>;

// Repeated mappings of one source lower the same arrays. Keep one unmodified
// definition per name before state sweeping and clock gating. Every mapping
// receives its own copy, including the first one.
class Memory_lowering_memo {
public:
  struct Key {
    std::string rtl;  // emitted body without the module name
    std::string reset_port;
    bool async_reset;
    std::string initializer;
    std::map<std::string, std::vector<bool>> observed;
    auto operator<=>(const Key&) const = default;
  };

  bool restore(hhds::GraphLibrary& target, const std::string& name, const Key& key) const;
  void remember(const hhds::GraphLibrary& source, const std::string& name, const Key& key);

private:
  hhds::GraphLibrary definitions_;
  std::map<std::string, Key> keys_;
};

// Replace memories selected for lowering with named child modules. Native
// memories whose cgen form is an inline array are also enclosed in a module.
// The returned definitions belong to the parents' scratch graph library.
// `max_bits` (0 = no limit) is the `auto` storage threshold only.
// `drop_init` (synth.drop_init): an array the design writes becomes an SRAM macro despite its power-on contents, which it loses.
// A lowered memory's read port whose readers all take constant Get_mask windows of its word has every bit outside
// those windows cleared at the module output, so the mapper drops the read mux logic of the bits nobody observes.
std::vector<std::shared_ptr<hhds::Graph>> build_memory_modules(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, Memory_fold mode, uint64_t max_bits,
                                                               bool drop_init, std::vector<Memory_row>* report = nullptr, const Direct_memory& direct = {},
                                                               Memory_lowering_memo* memo = nullptr);

// The part of a `cgen_memory_*` module name that tells which memory it encloses: its definition and its name there, whatever region of
// the definition holds it.
std::string memory_instance_key(const hhds::Node_class& mem);

// Enclose one Memory node of `parent` in its native instance module (the `cgen_memory_*` shape an
// inline-array memory gets from build_memory_modules): the node becomes a Sub of a new module in
// parent's library, marked attrs::memory_module. Returns that module.
std::shared_ptr<hhds::Graph> enclose_native_memory(hhds::Graph& parent, const hhds::Node_class& mem);
}  // namespace livehd::synth
