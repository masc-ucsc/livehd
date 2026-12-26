// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Verilog high impedance and shared nets, resolved while reading.
//
// Neither IR has a Z or a bus. A symbol that can hold a released bit gets a companion of the same width, its DRIVE:
// a bit of the companion is 0 where the bit of the symbol is released, and the value is `?` there. A net with several
// writers is defined once, from the value and the drive of all of them. This file holds what the analysis of one module
// body decides (Slang_context::release_info); slang_release.cpp holds the analysis and the lowering.

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"

// clang-format off
#include "slang/ast/Expression.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/text/SourceLocation.h"
// clang-format on

namespace slang_release {

// Drive strengths, weakest first. A bit is decided by the strongest writers that drive it.
// `pin` is what the outside does to a pin of the top module: every writer inside overrides it.
enum class Level : uint8_t { highz, weak, pull, pin, strong, supply };
struct Strength {
  Level zero = Level::strong;  // of a driven 0
  Level one = Level::strong;   // of a driven 1
  bool operator==(const Strength&) const = default;
  bool releases() const { return zero == Level::highz || one == Level::highz; }
};

enum class Net_kind : uint8_t { wire, wired_and, wired_or, pull0, pull1, supply0, supply1 };

// A net that one writer alone does not define.
struct Shared_net {
  Net_kind kind = Net_kind::wire;
  int bits = 0;
  std::vector<int64_t> cuts;  // the net is resolved per piece [cuts[i], cuts[i + 1])
};

// A set of bits, as sorted runs [first, end) that do not touch.
class Bit_runs {
public:
  using Run = std::pair<int64_t, int64_t>;

  bool add(int64_t lo, int64_t end);  // whether a bit is new
  bool empty() const { return runs_.empty(); }
  const std::vector<Run>& runs() const { return runs_; }
  std::vector<Run> within(int64_t lo, int64_t end) const;  // the runs, clipped
  auto operator<=>(const Bit_runs&) const = default;

private:
  std::vector<Run> runs_;
};

// Bits of an output that may be released although the companion does not tell.
struct Hidden_out {
  struct Part {
    Bit_runs bits;
    slang::SourceRange where;  // the form that hides them
  };
  Part hidden;
  Part stored;  // a register stored them: unknown, but driven
};

struct Issue {
  slang::SourceRange where;
  std::string code;
  std::string message;
  std::string hint;
  bool warning = false;
};

using Symbol_set = absl::flat_hash_set<const slang::ast::ValueSymbol*>;

// The ports an inout becomes besides its own, which is the output (compile.slang.inout_pair).
struct Pair_port {
  std::string drive;     // the output that says which bits the module drives
  std::string in;        // what the outside drives
  std::string in_drive;  // ... and which bits; "" for a pin of the top module, which always counts as driven
  bool driven = false;   // a writer in the module or in an instance drives the port
};

struct Info {
  Symbol_set tracked;  // has a companion
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Shared_net> shared;
  Symbol_set releases;  // can hold a released bit
  // Port name -> the name of its companion port.
  std::map<std::string, std::string, std::less<>> out_drive;
  std::map<std::string, std::string, std::less<>> in_drive;
  // Inputs with a pull inside the module, by port name: a digit per bit, msb first. The pull writes the parent's net: 0 or 1,
  // x for a pull to both, and z for a bit without one.
  std::map<std::string, std::string, std::less<>> in_pull;
  // Outputs whose net has a pull, a weak writer or a wired net type: what another writer of the parent's net would have to know.
  std::set<std::string, std::less<>> soft_out;
  // Outputs that release and that the body reads: the body does not see the other writers of the parent's net.
  std::set<std::string, std::less<>> echo_out;
  bool any_z = false;                                   // something in the body can release a bit
  std::map<std::string, Pair_port, std::less<>> pairs;  // by inout port name
  // Inouts read as outputs (compile.slang.inout_as_driven) that release a bit: the parent does not learn when.
  std::set<std::string, std::less<>> open_pads;
  std::vector<Issue> issues;
  // Outputs without a companion that the body leaves undriven: every bit (true) or some of them.
  std::map<std::string, bool, std::less<>> undriven_out;
  std::map<std::string, Hidden_out, std::less<>> hidden_out;
  bool open_nets = false;  // here or in an instance, nothing drives some bits of a net
  bool wildcards = false;  // ... a casez or a casex

  bool empty() const { return tracked.empty() && shared.empty(); }
};

// Where a module sends the bits of an input unchanged.
struct Through {
  bool sink = false;              // a shared net, an output that can release, or an input that is tested
  bool wild = false;              // a wildcard comparison
  std::set<std::string> outputs;  // ordinary outputs
};
using Through_map = std::map<std::string, Through, std::less<>>;

// The same for some released bits of one input: the bits of the outputs they reach.
struct Carried {
  struct Reach {
    bool sink = false;
    std::map<std::string, Bit_runs, std::less<>> outputs;
  };
  Reach hidden;
  Reach stored;       // through a register, which stores them as unknown
  bool wild = false;  // they reach a wildcard comparison
};

// The drive of a value of `bits` bits.
struct Drive {
  enum class Kind : uint8_t { ones, zero, uniform, mask };
  int bits = 0;
  Kind kind = Kind::ones;
  std::string v;                                   // uniform: a 0/1 integer; mask: `bits` bits, unsigned
  const slang::ast::Expression* enable = nullptr;  // uniform: the source condition behind `v`, when there is one
  bool active_low = false;                         // ... and whether `v` is its negation

  static Drive ones(int bits) { return {.bits = bits}; }
  static Drive zero(int bits) { return {.bits = bits, .kind = Kind::zero}; }
  bool full() const { return kind == Kind::ones; }
  bool none() const { return kind == Kind::zero; }
};

// One writer of a piece of a shared net, captured in temporaries.
struct Piece {
  int64_t lo = 0;
  int64_t width = 0;
  std::string value;  // `width` bits, unsigned
  Drive drive;
  Strength strength;
  slang::SourceRange where;
  int owner = 0;         // the inout connection of an instance that writes it, or `outside`
  int64_t owner_lo = 0;  // ... and the first bit of the port

  static constexpr int outside = -1;  // the external side of an inout port
};

// What an instance reads from the net on its inout: the resolution of every other writer.
struct Others {
  int64_t lo = 0;  // of the net
  int64_t width = 0;
  int owner = 0;
  int64_t owner_lo = 0;
  std::string value;  // wires
  std::string drive;
};

// The target of a port connection to a child's output: slang binds it as `target = <the port>`.
const slang::ast::Expression& output_target(const slang::ast::Expression& conn);

// How many of the leading terminals of a built-in gate are outputs; nullopt for a gate the reader does not lower.
std::optional<size_t> gate_outputs(const slang::ast::PrimitiveInstanceSymbol& gate);

}  // namespace slang_release
