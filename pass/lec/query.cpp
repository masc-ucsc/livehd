// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "query.hpp"

#include <cvc5/cvc5.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bus_name.hpp"
#include "cone_abc.hpp"
#include "cone_expand.hpp"
#include "cprop.hpp"
#include "debug_env.hpp"
#include "encode.hpp"
#include "file_utils.hpp"
#include "fork_race.hpp"
#include "fresh_solver.hpp"
#include "hash_util.hpp"
#include "host_mem.hpp"
#include "inline_sub.hpp"
#include "node_util.hpp"
#include "observe.hpp"
#include "occurrence_materialize.hpp"
#include "option_text.hpp"
#include "register_replica.hpp"
#include "release_align.hpp"
#include "split_selfref.hpp"
#include "state_classes.hpp"
#include "state_match.hpp"
#include "str_tools.hpp"

namespace livehd::lec {

namespace gu = livehd::graph_util;

namespace {
// There is deliberately NO design-size gate here: every design is attempted,
// and an attempt that outgrows memory is caught and reported (TIMEOUT-memory)
// -- see out_of_memory_detail and child_death_cause.

// The level at which a top input asserts the resets it reaches, read from the
// reset logic itself: bit 0 set = it asserts a reset when HIGH, bit 1 set = when
// LOW. The walk starts at every top-level Flop `reset_pin` (asserted high, or
// low under `negreset`) and Memory `reset` (always asserted high: tolg puts a
// NOT in front of an active-low one) and goes back through the operators whose
// effect on the asserted level does not depend on the other operands: NOT and
// an equality with zero invert it; AND, OR, a reduce-OR, a bit select
// (Get_mask, a constant SRA, Sext) and a mux's data arms keep it. A reset whose
// logic holds anything else (a mux select, XOR, a compare, state, an
// instance, or more than kResetConeBudget cells) says nothing about any input.
//
// Only used to correct the name heuristic below. Without it a bit-selected or
// derived reset gets the polarity its NAME suggests: `negedge rst_v[1]` and
// `wire rst_n = scan ? 1 : rst_a` both read as active-high (`rst_v`, `rst_a`),
// so the prologue drove the reset's INACTIVE level and the checked window held
// it asserted, where every write is blocked.
static absl::flat_hash_map<std::string, uint8_t> reset_input_polarity(std::initializer_list<hhds::Graph*> designs) {
  constexpr int kResetConeBudget = 64;
  absl::flat_hash_map<std::string, uint8_t> pol;
  for (auto* g : designs) {
    for (auto node : g->body().nodes(hhds::Node_order::forward)) {
      const auto op = gu::type_op_of(node);
      if (op != Ntype_op::Flop && op != Ntype_op::Memory) {
        continue;
      }
      const auto rst = gu::get_driver_of_sink_name(node, op == Ntype_op::Memory ? "reset" : "reset_pin");
      if (rst.is_invalid() || rst.is_const()) {
        continue;
      }
      bool low = false;
      if (op == Ntype_op::Flop) {
        if (auto neg = gu::get_driver_of_sink_name(node, "negreset"); !neg.is_invalid()) {
          if (!neg.is_const()) {
            continue;
          }
          low = !neg.is_known_false();
        }
      }
      absl::flat_hash_map<std::string, uint8_t> found;
      std::vector<std::pair<hhds::Pin_class, bool>> todo{
          {rst, low}
      };
      bool ok = true;
      int budget = kResetConeBudget;
      while (ok && !todo.empty()) {
        const auto [pin, inv] = todo.back();
        todo.pop_back();
        if (pin.is_const()) {
          continue;
        }
        if (--budget < 0) {
          ok = false;
          break;
        }
        if (gu::is_graph_input_pin(pin)) {
          found[std::string(gu::pin_name_of(pin))] |= inv ? uint8_t{2} : uint8_t{1};
          continue;
        }
        const auto drv = pin.get_master_node();
        const auto operands = gu::inp_sink_drivers(drv);
        switch (gu::type_op_of(drv)) {
          case Ntype_op::Not:
          case Ntype_op::And:
          case Ntype_op::Or :
          case Ntype_op::Ror:
            for (const auto& o : operands) {
              todo.emplace_back(o.driver, gu::type_op_of(drv) == Ntype_op::Not ? !inv : inv);
            }
            break;
          case Ntype_op::Get_mask:
          case Ntype_op::Sext    :
          case Ntype_op::SRA:
            // The value is operand 0; the bit positions must be constants.
            for (const auto& o : operands) {
              if (o.get_port_id() == 0) {
                todo.emplace_back(o.driver, inv);
              } else if (!o.driver.is_const()) {
                ok = false;
              }
            }
            break;
          case Ntype_op::EQ:
            if (operands.size() == 2 && operands[0].driver.is_const() != operands[1].driver.is_const()) {
              const auto& k = operands[0].driver.is_const() ? operands[0] : operands[1];
              const auto& v = operands[0].driver.is_const() ? operands[1] : operands[0];
              if (k.driver.is_known_false()) {
                todo.emplace_back(v.driver, !inv);
                break;
              }
            }
            ok = false;
            break;
          case Ntype_op::Mux:
            for (const auto& o : operands) {
              if (o.get_port_id() != 0) {
                todo.emplace_back(o.driver, inv);
              } else if (!o.driver.is_const()) {
                ok = false;  // the select picks which arm: its polarity is not fixed
              }
            }
            break;
          default: ok = false; break;
        }
      }
      if (!ok) {
        continue;
      }
      for (const auto& [name, bits] : found) {
        pol[name] |= bits;
      }
    }
  }
  return pol;
}

// Explicit reset inputs override structural detection on every design. Only a
// reset driven by the selected graph's own input can be controlled by the harness.
static Io_name_map<bool> detect_resets(const Lec_options& opts, const auto& ins, std::initializer_list<hhds::Graph*> designs) {
  Io_name_map<bool> reset_negset;
  if (opts.phase != "just_reset" && opts.phase != "after_reset") {
    return reset_negset;
  }
  // A polarity guessed from a name gives way to the one the reset logic states
  // (reset_input_polarity), when every reset the input reaches agrees on it.
  std::optional<absl::flat_hash_map<std::string, uint8_t>> structural;
  auto correct_by_structure = [&](std::string_view name, bool& low) {
    if (!structural) {
      structural = reset_input_polarity(designs);
    }
    if (auto it = structural->find(name); it != structural->end() && (it->second == 1 || it->second == 2)) {
      low = it->second == 2;
    }
  };
  if (!opts.reset.empty()) {
    std::vector<std::string> tokens;
    str_tools::append_csv_names(tokens, opts.reset);
    for (const auto& tok : tokens) {
      const auto colon = tok.find(':');
      const auto name = tok.substr(0, colon);
      bool low = false;
      if (colon == std::string::npos) {
        (void)str_tools::reset_name_polarity(name, low);
        correct_by_structure(name, low);
      } else {
        const auto polarity = tok.substr(colon + 1);
        low = polarity == "lo" || polarity == "low" || polarity == "n" || polarity == "0";
      }
      if (ins.contains(name)) {
        reset_negset[name] = low;
      }
    }
    return reset_negset;
  }
  for (auto* g : designs) {
    for (auto node : g->occurrences().nodes(hhds::Node_order::forward)) {  // descend hierarchy: flops at every level
      if (graph_util::type_op_of(node) != Ntype_op::Flop) {
        continue;
      }
      auto rst_d = graph_util::get_driver_of_sink_name(node, "reset_pin");
      if (rst_d.is_invalid() || !graph_util::is_graph_input_pin(rst_d) || rst_d.get_graph() != g) {
        continue;
      }
      auto nm = std::string(graph_util::pin_name_of(rst_d));
      if (nm.empty() || !ins.count(nm)) {
        continue;
      }
      bool negreset = false;
      if (auto neg_d = graph_util::get_driver_of_sink_name(node, "negreset"); neg_d.is_const()) {
        negreset = !graph_util::const_of(neg_d).is_known_false();
      }
      reset_negset[nm] = negreset;
    }
  }
  for (const auto& [name, info] : ins) {
    bool low = false;
    if (!reset_negset.contains(name) && str_tools::reset_name_polarity(name, low)) {
      correct_by_structure(name, low);
      reset_negset[name] = low;
    }
  }
  return reset_negset;
}

// Whether any state of the design has an ASYNC-marked reset. A step and its
// phases differ on it only inside a phase schedule (see encode.cpp).
bool has_async_reset(const hhds::Occurrence_node& state) {
  auto async = graph_util::get_driver_of_sink_name(state, "async");
  return async.is_const() && !graph_util::const_of(async).is_known_false();
}

// The kinds of memory reset in a design: bit 0 = some memory without an asynchronous one, bit 1 = some with one.
int memory_async_reset(hhds::Graph* g, const auto* collapsed) {
  int kinds = 0;
  for (auto node : g->occurrences(collapsed).nodes(hhds::Node_order::forward)) {
    if (graph_util::type_op_of(node) == Ntype_op::Memory) {
      auto async = node.base_node().attr(livehd::attrs::memory_async_reset);
      kinds |= async.has() && async.get() != 0 ? 2 : 1;
    }
  }
  return kinds;
}

// Says in the detail how many values Encoded::free_undef left open.
std::string free_undef_note(size_t n) {
  return n == 0 ? std::string{} : std::format("; {} undefined implementation value(s) left free (formal.lec.impl_x=free)", n);
}

// Introduces the values of Encoded::free_undef in a counterexample.
constexpr std::string_view kFree_undef_label = "| undefined implementation values (formal.lec.impl_x=free, not driven by any input): ";

// Strip the encoder's internal control prefixes so an unmatched cut point / output
// reads cleanly in a diagnostic. Next-state outputs are "\x01nxt:<hier>", other
// synthetic keys lead with a control byte; primary outputs are already clean.
std::string display_name(std::string_view name) {
  if (name.rfind("\x01nxt:", 0) == 0) {
    return "nxt:" + std::string(name.substr(5));
  }
  if (!name.empty() && static_cast<unsigned char>(name.front()) < 0x20) {
    // "\x01n:foo" / "\x01m:..." etc. -> drop the control byte and the kind tag.
    auto rest = name.substr(1);
    if (rest.size() >= 2 && rest[1] == ':') {
      return std::string(rest.substr(2));
    }
    return std::string(rest);
  }
  return std::string(name);
}

// cgen emits a stateful Memory through a `cgen_memory_*` wrapper whose internal
// storage is named `data`. Its plain-identifier-safe instance name carries the
// original Memory name as hex in `__lhdmem_h<hex>_e` (bus_name::parse_memory_storage,
// shared with pass/semdiff), so the round trip's wrapper state is an exact,
// reversible correspondence claim rather than a structural guess.
std::optional<std::string> decode_cgen_memory_correspondence(std::string_view name) {
  return state_match::memory_storage_key(canon_flop_name(name), '_', canon_flop_name);
}

// Whether anything but the flop's own next state reads its value. Stops at the
// first output, state cell or instance it reaches.
bool flop_value_is_read(const hhds::Occurrence_node& flop) {
  const auto self = flop.get_occurrence_index();
  absl::flat_hash_set<std::string> seen;
  std::vector<hhds::Occurrence_node> work{flop};
  while (!work.empty()) {
    const auto node = work.back();
    work.pop_back();
    for (const auto& edge : node.out_edges()) {
      if (graph_util::is_graph_output_pin(edge.sink)) {
        return true;
      }
      const auto sink = edge.sink.get_master_node();
      if (sink.get_occurrence_index() == self) {
        continue;
      }
      if (!Ntype::is_comb(graph_util::type_op_of(sink))) {
        return true;
      }
      if (seen.insert(box_node_key(sink)).second) {
        work.push_back(sink);
      }
    }
  }
  return false;
}

bool is_cgen_memory_storage_name(std::string_view name) { return decode_cgen_memory_correspondence(name).has_value(); }

std::string memory_correspondence_name(std::string_view name) {
  if (auto decoded = decode_cgen_memory_correspondence(name)) {
    return *decoded;
  }
  return canon_flop_name(name);
}

// POSITIONAL correspondence evidence for a Memory whose name cannot pair: its
// leaf name plus the iteration indices along its hierarchical path, outermost
// first. A Verilog generate and a Pyrope loop that build the same grid of
// memories agree on it although every path segment is spelled differently:
//   gen_row_1_gen_col_0_br_ram_flops_tile\.mem   (generate blocks)  -> "mem@1,0"
//   u_loop_0__li1.tile__li0.mem                  (Pyrope loops)     -> "mem@1,0"
// An index is a `__li<k>` loop-iteration suffix or a purely numeric token
// (between '_', '.', '\\', '[' or ']').
// The `<n>` of a compact loop's `u_loop_<n>` instance names the loop, not an
// iteration, so it is skipped. Linear in the name.
std::string memory_index_path(std::string_view hier_name) {
  const auto dot = hier_name.rfind('.');
  auto leaf = dot == std::string_view::npos ? hier_name : hier_name.substr(dot + 1);
  auto path = dot == std::string_view::npos ? std::string_view{} : hier_name.substr(0, dot);
  std::vector<std::string_view> toks;
  size_t start = 0;
  for (size_t i = 0; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '_' || path[i] == '.' || path[i] == '\\' || path[i] == '[' || path[i] == ']') {
      toks.push_back(path.substr(start, i - start));
      start = i + 1;
    }
  }
  auto numeric = [](std::string_view t) { return !t.empty() && std::all_of(t.begin(), t.end(), [](char c) { return c >= '0' && c <= '9'; }); };
  std::string out{leaf};
  out += '@';
  bool first = true;
  for (size_t i = 0; i < toks.size(); ++i) {
    std::string_view idx;
    if (numeric(toks[i]) && !(i >= 2 && toks[i - 2] == "u" && toks[i - 1] == "loop")) {
      idx = toks[i];
    } else if (i >= 1 && toks[i - 1].empty() && toks[i].size() > 2 && toks[i].starts_with("li") && numeric(toks[i].substr(2))) {
      idx = toks[i].substr(2);  // `<name>__li<k>`: the empty token is the doubled '_'
    } else {
      continue;
    }
    out += first ? "" : ",";
    out += idx;
    first = false;
  }
  return out;
}

// cvc5's OWN reason for an undecided check, read from the result and never assumed to be the timeout.
//   TIMEOUT / RESOURCEOUT / INTERRUPTED   a clock/step limit: TIMEOUT-budget
//   MEMOUT                                 cvc5 ran out of memory: TIMEOUT-memory
//   INCOMPLETE / UNSUPPORTED / REQUIRES_* / OTHER
//                                          this engine cannot check this functionality
//                                          (another engine or profile may; the portfolio goes on)
//   UNKNOWN_REASON                         cvc5 gave NO reason: a bug, REFUTED-unexplained
// The wording below is what undecided_outcome / undecided_cause (property_types.hpp) classify.
std::string cvc5_undecided_detail(const cvc5::Result& r, int budget_units) {
  std::ostringstream name;
  name << r.getUnknownExplanation();
  const std::string why = name.str();
  switch (r.getUnknownExplanation()) {
    case cvc5::UnknownExplanation::MEMOUT     : return " (out of memory: cvc5 reported " + why + ", a resource limit; the run is TIMEOUT-memory)";
    case cvc5::UnknownExplanation::TIMEOUT    :
    case cvc5::UnknownExplanation::RESOURCEOUT:
    case cvc5::UnknownExplanation::INTERRUPTED:
      return " (work_budget exhausted (formal.work_budget" + (budget_units > 0 ? "=" + std::to_string(budget_units) + " units)" : std::string{"=0)"})
             + ": cvc5 reported " + why + ", a resource limit; a resource limit is a TIMEOUT; raise --set formal.work_budget)";
    case cvc5::UnknownExplanation::UNKNOWN_REASON: return " (cvc5 gave NO reason (" + why + "): this is a bug; please report it)";
    default                                      : return " (cvc5 cannot check this functionality: it reported " + why + "; another engine or profile may)";
  }
}

// An in-process std::bad_alloc caught at a query entry point (the encoder or a
// solver outgrew the memory backstop). Classifies TIMEOUT-memory.
std::string out_of_memory_detail(std::string_view where, std::string_view what) {
  const auto shared = livehd::cost::host_budget_note();  // the budget is host-wide: name who else holds it
  return std::format("out of memory in {} ({}): the memory backstop (RLIMIT_AS) denied an allocation{}; the run is TIMEOUT-memory", where, what,
                     shared.empty() ? std::string{} : " (" + shared + ")");
}

// Join a (sorted) token list, capping the count so a 1000-flop bank doesn't bury
// the message; appends "(+N more)" when truncated.
std::string join_capped(std::vector<std::string> toks, size_t cap = 24) {
  std::sort(toks.begin(), toks.end());
  std::string out;
  size_t shown = std::min(cap, toks.size());
  for (size_t i = 0; i < shown; ++i) {
    if (!out.empty()) {
      out += ", ";
    }
    out += toks[i];
  }
  if (toks.size() > cap) {
    out += ", (+" + std::to_string(toks.size() - cap) + " more)";
  }
  return out;
}

// When blackbox-input cut points (bbin:) dominate the impl-only set, the impl
// instantiates library cells the encoder has no definition for — a
// technology-mapped netlist checked without its cell models. Surface the
// gensim/--lib recipe instead of leaving only a wall of cell pins.
std::string bbin_models_hint(const std::vector<std::string>& unmatched_impl) {
  size_t n = 0;
  for (const auto& s : unmatched_impl) {
    n += s.rfind("bbin:", 0) == 0 ? 1 : 0;
  }
  if (n == 0 || n * 2 < unmatched_impl.size()) {
    return {};
  }
  return "; hint: the impl instantiates library cells with no definition (a tech-mapped netlist without its cell models) — "
         "generate models with `lhd pass liberty gensim <file.lib> --emit-dir lg:models` and re-run with `--lib lg:models`";
}

// Regroup one-bit state keys named by the bus-expansion standard
// (core/bus_name.hpp): bit i of register `r` is `r[i]`. A standard-cell
// netlist read back as Verilog with its cell models inlined carries each
// cell's state one hierarchy level down (`r[i].flop_16`, `r[i].IQ`); a
// one-bit register keeps its plain name and so reads back as `r.flop_16`
// (bus_name::cell_state_owner, which also undoes cgen's `_cgen<N>` instance
// uniquifier).
// `raw` maps a key to the hierarchical name it was made from (canon_flop_name
// flattens '.' to '_', which would make the model segment ambiguous); a key
// without one is parsed in its canonical spelling.
//
// Keep declared indices until the reference register is known. In particular,
// a flattened hierarchy prefix can leave several possible source ranges.
struct Indexed_register {
  std::map<int64_t, std::string> bits;
  bool model_only = false;  // lone `r.<state>` shape
  bool broken = false;

  // Only after fits_register has checked both endpoints.
  std::vector<std::string> take_bits(int width, int32_t lsb) {
    std::vector<std::string> ordered(static_cast<size_t>(width));
    for (auto& [index, key] : bits) {
      ordered[livehd::bus_name::ordinal_of(lsb, index)] = std::move(key);
    }
    return ordered;
  }
};

Io_name_map<Indexed_register> indexed_registers(const Io_name_map<int>& side, const Io_name_map<int>& other, const Io_name_map<std::string>& raw) {
  Io_name_map<Indexed_register> indexed;
  for (const auto& [key, width] : side) {
    if (width != 1 || other.contains(key)) {
      continue;
    }
    std::string base;
    int64_t index = 0;
    bool lone = false;
    if (auto rit = raw.find(key); rit != raw.end()) {
      const auto logical = gu::logical_hier_name(rit->second);
      if (auto p = livehd::bus_name::parse_register_piece(logical, /*allow_model_suffix=*/true)) {
        base = canon_flop_name(p->base);
        index = p->index;
      } else if (auto owner = livehd::bus_name::cell_state_owner(logical)) {
        base = canon_flop_name(*owner);
        lone = true;
      } else {
        continue;
      }
    } else if (auto p = livehd::bus_name::parse_register_piece(key, /*allow_model_suffix=*/true, '_')) {
      base = std::string{p->base};
      index = p->index;
    } else {
      continue;
    }
    if (base.empty()) {
      continue;
    }
    auto& g = indexed[base];
    g.model_only |= lone;
    if (!g.bits.emplace(index, key).second || (g.model_only && g.bits.size() > 1)) {
      g.broken = true;  // duplicate index or mixed model/index shapes
    }
  }
  return indexed;
}

int32_t register_lsb(const Io_name_map<int32_t>& ranges, const std::string& key) {
  const auto it = ranges.find(key);
  return it == ranges.end() ? 0 : it->second;
}

// The exact source base supplies the declared width. Only retained bits
// enter the correspondence, and each tied next-state bit is rechecked.
Io_name_map<std::vector<std::string>> bus_bit_groups(const Io_name_map<int>& side, const Io_name_map<int>& other, const Io_name_map<std::string>& raw,
                                                     const Io_name_map<int32_t>& packed_lsb) {
  Io_name_map<std::vector<std::string>> out;
  for (auto& [base, g] : indexed_registers(side, other, raw)) {
    const auto wide = other.find(base);
    if (g.broken || wide == other.end() || side.contains(base) || (g.model_only && wide->second != 1)) {
      continue;
    }
    const auto lsb = g.model_only ? 0 : register_lsb(packed_lsb, base);
    if (livehd::state_match::fits_register(wide->second, lsb, g.bits)) {
      out.emplace(base, g.take_bits(wide->second, lsb));
    }
  }
  return out;
}
}  // namespace

std::vector<std::pair<std::string, std::string>> parse_match_pairs(std::string_view text) {
  std::vector<std::pair<std::string, std::string>> out;
  size_t i = 0;
  while (i < text.size()) {
    size_t end = text.find_first_of(",;\n", i);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    std::string_view line = text.substr(i, end - i);
    i = end + 1;
    // trim surrounding whitespace
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) {
      line.remove_prefix(1);
    }
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) {
      line.remove_suffix(1);
    }
    if (line.empty() || line.front() == '#') {
      continue;
    }
    // split on '=' (preferred) or whitespace into exactly two names
    size_t sep = line.find('=');
    if (sep == std::string_view::npos) {
      sep = line.find_first_of(" \t");
    }
    if (sep == std::string_view::npos) {
      continue;  // a lone token is not a correspondence; ignore
    }
    auto trim = [](std::string_view s) {
      while (!s.empty() && (std::isspace(static_cast<unsigned char>(s.front())) || s.front() == '=')) {
        s.remove_prefix(1);
      }
      while (!s.empty() && (std::isspace(static_cast<unsigned char>(s.back())) || s.back() == '=')) {
        s.remove_suffix(1);
      }
      return s;
    };
    std::string_view a = trim(line.substr(0, sep));
    std::string_view b = trim(line.substr(sep + 1));
    if (!a.empty() && !b.empty()) {
      out.emplace_back(std::string(a), std::string(b));
    }
  }
  return out;
}

absl::flat_hash_set<std::string> match_state_names(hhds::Graph* root) {
  absl::flat_hash_set<std::string> names;
  if (!root) {
    return names;
  }
  // A top occurrence top.u.inner.q can be named inner.q in the proof
  // of u. Walk actual definition boundaries, not arbitrary dotted suffixes:
  // a field separator in a tuple register does not introduce a definition.
  absl::flat_hash_set<hhds::Graph*> visited;
  std::vector<std::shared_ptr<hhds::Graph>> children;
  auto collect = [&](hhds::Graph* g) {
    for (auto n : g->occurrences().nodes()) {
      const auto op = graph_util::type_op_of(n);
      if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
        names.insert(canon_flop_name(n.get_hier_name()));
        names.insert(canon_flop_name(n.get_name()));
      }
    }
    for (auto n : g->body().nodes()) {
      if (graph_util::type_op_of(n) == Ntype_op::Sub) {
        if (auto child = n.get_subnode_graph(); child && visited.insert(child.get()).second) {
          children.push_back(std::move(child));
        }
      }
    }
  };
  visited.insert(root);
  collect(root);
  for (size_t i = 0; i < children.size(); ++i) {
    collect(children[i].get());
  }
  return names;
}

std::string match_names_error(hhds::Graph* ref, hhds::Graph* impl, const std::vector<std::pair<std::string, std::string>>& pairs) {
  if (pairs.empty()) {
    return {};
  }
  const auto rn = match_state_names(ref);
  const auto in = match_state_names(impl);
  std::string error;
  for (const auto& [r, i] : pairs) {
    if (!rn.contains(canon_flop_name(r))) {
      error += std::format("unresolved reference state '{}'; ", r);
    }
    if (!in.contains(canon_flop_name(i))) {
      error += std::format("unresolved implementation state '{}'; ", i);
    }
  }
  return error.empty() ? error : "formal.lec.match: " + error;
}

std::vector<std::pair<std::string, std::string>> validate_uncertain_pairs(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& base,
                                                                          const std::vector<std::pair<std::string, std::string>>& pairs,
                                                                          std::vector<std::string>* reasons) {
  std::vector<std::pair<std::string, std::string>> out;
  if (ref == nullptr || impl == nullptr || pairs.empty()) {
    return out;
  }
  // EVERY flop the engine will key (canonical hier name), collected over the
  // full hierarchy — the miter cuts flops at every descended level
  // (forward_hier), so the collision guards below must see them all: an alias
  // whose name coincides with a DESCENDANT flop's canon name would silently
  // fuse two same-side flops onto one cut key (shared current-state symbol,
  // one next-state transition dropped by map overwrite) — a false-PROVEN
  // hazard, not a lost proof. Collecting without the collapse opacity the
  // engine may apply is a strict superset: at worst a valid pair is dropped
  // (conservative). The tier-2 producer itself only ever names top-level
  // flops; hierarchy matters here purely for collision detection.
  struct Vflop {
    int count = 0;
    int width = 0;
    int32_t packed_lsb = 0;
    bool has_init = false;
    std::string init;  // serialized reset/init const ("" when none)
  };
  auto collect = [](hhds::Graph* g) {
    absl::flat_hash_map<std::string, Vflop> m;
    // occurrences: builds a name-keyed map, no topological order needed. (`init`
    // is last-wins under an ambiguous name, but the reader below drops any pair
    // whose count != 1, so an ambiguous entry is never read.) It must be the
    // LOOP-EXPANDING view (grouped_hierarchy is expand_loops=false) so the
    // census is a superset of the encoder's cut keys, which come from
    // occurrences(opaque) and include every `__li<r>` replica flop.
    for (auto node : g->occurrences().nodes()) {
      auto op = graph_util::type_op_of(node);
      if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Latch) {
        continue;
      }
      auto& f = m[canon_flop_name(node.get_hier_name())];
      ++f.count;
      f.width = graph_util::bits_of(node.get_driver_pin(0));
      f.packed_lsb = node.base_node().attr(attrs::packed_lsb).get_or(0);
      if (auto d = graph_util::get_driver_of_sink_name(node, "initial"); d.is_const()) {
        f.has_init = true;
        f.init = graph_util::const_of(d).serialize();
      }
    }
    return m;
  };
  auto rmap = collect(ref);
  auto imap = collect(impl);
  // Names already spoken for by the explicit (certain) formal.lec.match set.
  absl::flat_hash_set<std::string> taken;
  for (const auto& [mr, mi] : base.match) {
    taken.insert(canon_flop_name(mr));
    taken.insert(canon_flop_name(mi));
  }
  auto drop = [&](const std::string& rn, const std::string& in, std::string_view why) {
    if (reasons != nullptr) {
      reasons->push_back(rn + "<->" + in + ": " + std::string(why));
    }
  };
  // An exact same-base packed/scalar split is stronger evidence than semdiff's
  // speculative one-to-one signature match.  In particular, a mapped N-bit
  // register named `state` becomes `state[0] .. state[N-1]` (core/bus_name.hpp).
  // Pairing just one of those scalar cells (often `state[1]`) to the packed
  // `state` aliases a 1-bit term onto an N-bit cut and also hides that member
  // from the exact packed-to-bits bridge used by both proof engines.  Reject
  // complete and projected same-base shapes here; unrelated width-changing
  // tier-2 pairs remain legal and retain their ordinary self-certifying/reset-backed
  // discipline.
  Io_name_map<int> rwidth, iwidth;
  Io_name_map<int32_t> ref_lsb;
  for (const auto& [k, f] : rmap) {
    rwidth[k] = f.count == 1 ? f.width : 0;
    if (f.packed_lsb) {
      ref_lsb.emplace(k, f.packed_lsb);
    }
  }
  for (const auto& [k, f] : imap) {
    iwidth[k] = f.count == 1 ? f.width : 0;
  }
  const auto impl_groups = bus_bit_groups(iwidth, rwidth, {}, ref_lsb);
  auto exact_packed_scalar_member = [&](const std::string& rc, const std::string& ic) {
    auto ri = rmap.find(rc);
    if (ri == rmap.end() || ri->second.width <= 1 || imap.contains(rc)) {
      return false;
    }
    auto grp = impl_groups.find(rc);
    return grp != impl_groups.end() && static_cast<int>(grp->second.size()) == ri->second.width
           && std::find(grp->second.begin(), grp->second.end(), ic) != grp->second.end();
  };
  for (const auto& [rn, in] : pairs) {
    std::string rc = canon_flop_name(rn);
    std::string ic = canon_flop_name(in);
    if (rc.empty() || ic.empty() || rc == ic) {
      continue;  // empty or already-agreeing names alias to nothing — a no-op, not an error
    }
    auto ri = rmap.find(rc);
    auto ii = imap.find(ic);
    if (ri == rmap.end() || ii == imap.end()) {
      drop(rn, in, "flop no longer exists");
      continue;
    }
    if (ri->second.count != 1 || ii->second.count != 1) {
      drop(rn, in, "canonical name is ambiguous on its side");
      continue;
    }
    if (exact_packed_scalar_member(rc, ic)) {
      drop(rn, in, "member of exact packed/scalar state split");
      continue;
    }
    // The alias (canon(impl) -> canon(ref)) is applied to BOTH designs' walks:
    // an impl name that exists as a ref flop (or vice versa) would silently
    // remap tier-1 state, so such pairs never inject.
    if (rmap.contains(ic) || imap.contains(rc)) {
      drop(rn, in, "name collides with the other side's tier-1 flop space");
      continue;
    }
    if (taken.contains(rc) || taken.contains(ic)) {
      drop(rn, in, "conflicts with an explicit formal.lec.match entry or an earlier pair");
      continue;
    }
    // An init-less REFERENCE register is an unknown, don't-care power-on value
    // under gold_x=ignore (the default), so the pair's relation is initially
    // true by choosing it equal to the impl's -- whatever the impl's reset
    // value (semdiff's reset-agnostic phase pairs a data-path reset against a
    // reset pin this way). Under gold_x=zero it is a canonical zero instead,
    // and an init-less IMPL register is arbitrary: both keep the equality rule.
    const bool ref_dont_care = !ri->second.has_init && base.gold_x != "zero";
    if (!ref_dont_care && (ri->second.has_init != ii->second.has_init || ri->second.init != ii->second.init)) {
      drop(rn, in, "reset/init values differ (tier-2 pair precondition)");
      continue;
    }
    taken.insert(rc);
    taken.insert(ic);
    out.emplace_back(rn, in);
  }
  return out;
}

namespace {

// ── auto portfolio (formal.engine=auto) ────────────────────────────────────────
// Race the inductive flop-cut miter and the BMC-from-reset engine, and take the
// first TRUSTWORTHY verdict. The pairing is complementary: the inductive miter
// PROVES (deep state — e.g. a register file), BMC finds shallow REAL bugs. The
// content is the verdict-trust asymmetry:
//   inductive Proven (UNSAT + complete correspondence) -> trust as PASS;
//   BMC Refuted (reachable CEX from reset)             -> trust as FAIL + witness;
//   inductive Refuted (single-step assumes ARBITRARY equal state, so the CEX may
//        be an unreachable step-case)                  -> a HINT, never a FAIL;
//   BMC bounded-Proven (no CEX <= bound)               -> NOT a full PASS;
//   neither trustworthy                                -> inconclusive.
// cvc5 cross-instance thread-safety is unverified, so we race separate PROCESSES
// (fork two workers) — free timeout/kill, no threading landmine. formal.work_budget
// bounds each child's checkSat, but NOT cvc5 preprocessing (push/NonClausalSimp)
// or one eager CaDiCaL solve, so the parent also enforces a WALL deadline on the
// race (race_deadline_ms) and SIGKILLs a racer that outlives it -> Unknown.

void put_u32(std::string& b, uint32_t v) { b.append(reinterpret_cast<const char*>(&v), sizeof v); }
// Native-endian POD i64, the same scheme the inlined elapsed_work / solve_work
// memcpys already use (they predate this helper and are left as they are).
void put_i64(std::string& b, int64_t v) { b.append(reinterpret_cast<const char*>(&v), sizeof v); }
void put_u64(std::string& b, uint64_t v) { b.append(reinterpret_cast<const char*>(&v), sizeof v); }
void put_str(std::string& b, std::string_view s) {
  put_u32(b, static_cast<uint32_t>(s.size()));
  b.append(s.data(), s.size());
}

// Structured witness-trace codec, factored out so the lec (Query_result) and
// verify (Verify_result) result codecs both round-trip a Witness_trace with the
// same bytes. Layout: reset_cycles, diverge_cycle (u32; -1 -> 0xffffffff),
// diverge_outputs list, then the cycles: count, and per cycle {reset_asserted
// byte, inputs {count, per input name+value+width}}.
void put_trace(std::string& b, const Witness_trace& tr) {
  put_u32(b, static_cast<uint32_t>(tr.reset_cycles));
  put_u32(b, static_cast<uint32_t>(tr.diverge_cycle));
  put_u32(b, static_cast<uint32_t>(tr.diverge_outputs.size()));
  for (const auto& s : tr.diverge_outputs) {
    put_str(b, s);
  }
  put_u32(b, static_cast<uint32_t>(tr.cycles.size()));
  for (const auto& c : tr.cycles) {
    b.push_back(static_cast<char>(c.reset_asserted ? 1 : 0));
    put_u32(b, static_cast<uint32_t>(c.inputs.size()));
    for (const auto& in : c.inputs) {
      put_str(b, in.name);
      put_str(b, in.value);
      put_u32(b, static_cast<uint32_t>(in.width));
    }
  }
  // F7 root cut (best-effort TAIL — a reader that stops before it keeps defaults).
  put_str(b, tr.root_key);
  put_u32(b, static_cast<uint32_t>(tr.root_cycle));  // -1 round-trips via 0xffffffff
  put_str(b, tr.root_ref);
  put_str(b, tr.root_impl);
  put_str(b, tr.root_src);
  // The start state (formal verify): the registers, then the arrays.
  b.push_back(static_cast<char>(tr.start_known ? 1 : 0));
  put_u32(b, static_cast<uint32_t>(tr.start_regs.size()));
  for (const auto& in : tr.start_regs) {
    put_str(b, in.name);
    put_str(b, in.value);
    put_u32(b, static_cast<uint32_t>(in.width));
  }
  put_u32(b, static_cast<uint32_t>(tr.start_arrays.size()));
  for (const auto& a : tr.start_arrays) {
    put_str(b, a.key);
    put_str(b, a.name);
    put_u32(b, static_cast<uint32_t>(a.addr_w));
    put_u32(b, static_cast<uint32_t>(a.bits));
    put_u32(b, static_cast<uint32_t>(a.size));
    put_str(b, a.fill);
    put_u32(b, static_cast<uint32_t>(a.entries.size()));
    for (const auto& [at, v] : a.entries) {
      put_str(b, at);
      put_str(b, v);
    }
  }
}

// ── Cvc5_stats codec (lhd.stats) ─────────────────────────────────────────
// Shared by BOTH result codecs, for the reason spelled out at serialize_result's
// tail: the solve runs in a FORKED CHILD that _exit(0)s, so a field that is not
// on the wire comes back all-zeros in the parent with no warning. The stats
// struct is entirely produced inside those children, so ALL of it has to ride
// here or `--stats` reports a wall of zeros on every forking path (auto
// portfolio, case split, verify strategy race) while being correct only under
// --workdir -- exactly the shape of the four bugs this file already documents.
//
// Layout: i32 solvers, every int64 scalar in DECLARATION ORDER (see
// solve_stats.hpp), the deep_active byte, deep_clauses, then the four histograms
// as u32 count + (key, value) pairs. clause_widths is keyed by uint64_t, the
// other three by string.
void put_cvc5_stats(std::string& b, const Cvc5_stats& st) {
  put_u32(b, static_cast<uint32_t>(st.solvers));
  put_i64(b, st.checks);
  put_i64(b, st.atoms);
  put_i64(b, st.input_atoms);
  put_i64(b, st.clause_literals);
  put_i64(b, st.conflicts);
  put_i64(b, st.decisions);
  put_i64(b, st.propagations);
  put_i64(b, st.restarts);
  put_i64(b, st.learnt_literals);
  put_i64(b, st.tot_literals);
  put_i64(b, st.max_literals);
  put_i64(b, st.theory_lemmas);
  put_i64(b, st.theory_conflicts);
  put_i64(b, st.resource_units);
  put_i64(b, st.total_ms);
  put_i64(b, st.cnf_ms);
  put_i64(b, st.theory_check_ms);
  b.push_back(static_cast<char>(st.deep_active ? 1 : 0));
  put_i64(b, st.deep_clauses);
  auto put_smap = [&b](const std::map<std::string, uint64_t>& m) {
    put_u32(b, static_cast<uint32_t>(m.size()));
    for (const auto& [k, v] : m) {
      put_str(b, k);
      put_u64(b, v);
    }
  };
  put_smap(st.lemma_kinds);
  put_smap(st.resource_steps);
  put_u32(b, static_cast<uint32_t>(st.clause_widths.size()));
  for (const auto& [k, v] : st.clause_widths) {
    put_u64(b, k);
    put_u64(b, v);
  }
  put_smap(st.deep_lemma_kinds);
}

// Serialize a Query_result over the worker pipe (same binary on both ends, so
// native-endian POD is fine). Layout: verdict byte, witness, detail, engine,
// elapsed_work (i64), then the two unmatched-cut-point lists. Solver-only time is
// a best-effort tail so older/truncated worker blobs retain their old meaning.
std::string serialize_result(const Query_result& r) {
  std::string b;
  b.push_back(static_cast<char>(static_cast<uint8_t>(r.verdict)));
  put_str(b, r.witness);
  put_str(b, r.detail);
  put_str(b, r.engine);
  int64_t ms = r.elapsed_work;
  b.append(reinterpret_cast<const char*>(&ms), sizeof ms);
  put_u32(b, static_cast<uint32_t>(r.unmatched_ref.size()));
  for (const auto& s : r.unmatched_ref) {
    put_str(b, s);
  }
  put_u32(b, static_cast<uint32_t>(r.unmatched_impl.size()));
  for (const auto& s : r.unmatched_impl) {
    put_str(b, s);
  }
  put_u32(b, static_cast<uint32_t>(r.checked_steps));
  put_u32(b, static_cast<uint32_t>(r.output_checks));
  put_u32(b, static_cast<uint32_t>(r.reset_hold));
  put_trace(b, r.trace);     // structured witness (the simfail reproduction sequence)
  put_str(b, r.split_used);  // strategy-hint selector (same binary both ends)
  put_u32(b, static_cast<uint32_t>(r.uncertain_pairs_used.size()));
  for (const auto& [rn, in] : r.uncertain_pairs_used) {
    put_str(b, rn);
    put_str(b, in);
  }
  put_u32(b, static_cast<uint32_t>(r.cone_proven.size()));  // best-effort tail (mirror deserialize)
  for (const auto& d : r.cone_proven) {
    put_str(b, d);
  }
  // Encoder-REFUSAL flag. This codec is the process boundary of
  // the auto ind|bmc fork race, so a field missing here is SILENTLY LOST: the
  // parent then sees unsupported=false and the CLI reports a clean exit-0
  // "inconclusive" for a design the encoder never even encoded. Found exactly
  // that way — `lhd lec` on a latch design still exited 0 after M0 because the
  // flag died in the fork. Tail field: an older/truncated blob just leaves it
  // false, which is the pre-existing behavior.
  b.push_back(static_cast<char>(r.unsupported ? 1 : 0));
  // Empty-miter flag, same process boundary and the same silent-loss trap as the
  // refusal byte above: lose it in the fork and the parent sees
  // nothing_compared=false, so an empty comparison reports a clean exit-0 pass.
  b.push_back(static_cast<char>(r.nothing_compared ? 1 : 0));
  // Bounded-proof qualifier, same process boundary and the same silent-loss
  // trap: lose it in the fork and the parent sees an UNBOUNDED Proven for a
  // 6-cycle claim -- and hierarchically discharges a parent's premise with it.
  b.push_back(static_cast<char>(r.bounded ? 1 : 0));
  // cvc5 solve statistics (lhd.stats). Same tail discipline, and the same
  // silent-loss trap: the whole solve happens in the child, so WITHOUT this the
  // parent's `--stats` report is all zeros on every forked path. Strict tail,
  // no version byte: an older/truncated blob just leaves Cvc5_stats{}.
  put_cvc5_stats(b, r.cvc5);
  put_u32(b, static_cast<uint32_t>(r.loop_certificates.size()));
  for (const auto& certificate : r.loop_certificates) {
    put_str(b, certificate);
  }
  put_i64(b, r.solve_work);  // best-effort tail: solver-only budget accounting
  b.push_back(static_cast<char>(r.packed_scalar_step_proven ? 1 : 0));
  b.push_back(static_cast<char>(r.packed_scalar_base_proven ? 1 : 0));
  put_str(b, r.step_cex);  // best-effort tail: the induction-step CEX behind a weak verdict
  b.push_back(static_cast<char>(r.tested));
  b.push_back(static_cast<char>(r.sampling.requested));
  b.push_back(static_cast<char>(r.sampling.reached));
  for (auto value : {r.sampling.vectors, r.sampling.traces, r.sampling.partial, r.sampling.queries, r.sampling.unknown, r.sampling.watched, r.sampling.leads,
                     r.sampling.solve_us}) {
    put_i64(b, static_cast<int64_t>(value));
  }
  put_u32(b, static_cast<uint32_t>(r.arms.size()));
  for (const auto& arm : r.arms) {
    put_str(b, arm.engine);
    put_str(b, arm.profile);
    put_str(b, arm.verdict);
    put_i64(b, arm.elapsed_work);
    b.push_back(static_cast<char>(arm.won));
    b.push_back(static_cast<char>(arm.killed));
    b.push_back(static_cast<char>(arm.queued));
  }
  // The deciding sub-result's detail (Query_result::cause_detail). Same tail
  // discipline: an older/truncated blob leaves it empty, which classifies the
  // concatenated `detail` exactly as before the field existed.
  put_str(b, r.cause_detail);
  // Work-allowance exhaustion flags. Same process boundary, same silent-loss
  // trap: a forked solver that ran out of formal.work_budget (Solver_deadline)
  // sets them in the child, and the parent's retry/reservation logic reads them.
  // They used to be set only by the parent's (retired) wall kill.
  b.push_back(static_cast<char>((r.budget_killed ? 1 : 0) | (r.ind_budget_killed ? 2 : 0)));
  return b;
}

bool get_u32(std::string_view& b, uint32_t& v) {
  if (b.size() < sizeof v) {
    return false;
  }
  std::memcpy(&v, b.data(), sizeof v);
  b.remove_prefix(sizeof v);
  return true;
}
bool get_i64(std::string_view& b, int64_t& v) {
  if (b.size() < sizeof v) {
    return false;
  }
  std::memcpy(&v, b.data(), sizeof v);
  b.remove_prefix(sizeof v);
  return true;
}
bool get_u64(std::string_view& b, uint64_t& v) {
  if (b.size() < sizeof v) {
    return false;
  }
  std::memcpy(&v, b.data(), sizeof v);
  b.remove_prefix(sizeof v);
  return true;
}
bool get_str(std::string_view& b, std::string& s) {
  uint32_t n = 0;
  if (!get_u32(b, n) || b.size() < n) {
    return false;
  }
  s.assign(b.data(), n);
  b.remove_prefix(n);
  return true;
}

// Inverse of put_trace. Returns false on a truncated blob (may leave `tr`
// partially filled and `b` mid-record). The lec codec treats a truncation as
// "optional tail absent" (its caller returns true); the verify codec treats the
// trace as a required per-Prop_result field.
bool get_trace(std::string_view& b, Witness_trace& tr) {
  uint32_t rc = 0, dc = 0, dn = 0;
  if (!get_u32(b, rc) || !get_u32(b, dc) || !get_u32(b, dn)) {
    return false;
  }
  tr.reset_cycles = static_cast<int>(rc);
  tr.diverge_cycle = static_cast<int>(dc);  // 0xffffffff -> -1 round-trips
  tr.diverge_outputs.clear();
  for (uint32_t i = 0; i < dn; ++i) {
    std::string s;
    if (!get_str(b, s)) {
      return false;
    }
    tr.diverge_outputs.push_back(std::move(s));
  }
  uint32_t nc = 0;
  if (!get_u32(b, nc)) {
    return false;
  }
  tr.cycles.clear();
  for (uint32_t i = 0; i < nc; ++i) {
    if (b.empty()) {
      return false;
    }
    Witness_cycle cyc;
    cyc.reset_asserted = b.front() != 0;
    b.remove_prefix(1);
    uint32_t ni = 0;
    if (!get_u32(b, ni)) {
      return false;
    }
    for (uint32_t j = 0; j < ni; ++j) {
      Witness_in in;
      uint32_t w = 0;
      if (!get_str(b, in.name) || !get_str(b, in.value) || !get_u32(b, w)) {
        return false;
      }
      in.width = static_cast<int>(w);
      cyc.inputs.push_back(std::move(in));
    }
    tr.cycles.push_back(std::move(cyc));
  }
  // F7 root cut — optional tail; a truncated blob leaves the root_* defaults.
  uint32_t rcyc = 0;
  if (!(get_str(b, tr.root_key) && get_u32(b, rcyc) && get_str(b, tr.root_ref) && get_str(b, tr.root_impl) && get_str(b, tr.root_src))) {
    return true;
  }
  tr.root_cycle = static_cast<int>(rcyc);
  // The start state, written after the root cut.
  if (b.empty()) {
    return true;
  }
  tr.start_known = b.front() != 0;
  b.remove_prefix(1);
  uint32_t nr = 0;
  if (!get_u32(b, nr)) {
    return false;
  }
  tr.start_regs.clear();
  for (uint32_t i = 0; i < nr; ++i) {
    Witness_in in;
    uint32_t w = 0;
    if (!get_str(b, in.name) || !get_str(b, in.value) || !get_u32(b, w)) {
      return false;
    }
    in.width = static_cast<int>(w);
    tr.start_regs.push_back(std::move(in));
  }
  uint32_t na = 0;
  if (!get_u32(b, na)) {
    return false;
  }
  tr.start_arrays.clear();
  for (uint32_t i = 0; i < na; ++i) {
    Witness_trace::Array_start a;
    uint32_t aw = 0, bits = 0, size = 0, ne = 0;
    if (!get_str(b, a.key) || !get_str(b, a.name) || !get_u32(b, aw) || !get_u32(b, bits) || !get_u32(b, size) || !get_str(b, a.fill) || !get_u32(b, ne)) {
      return false;
    }
    a.addr_w = static_cast<int>(aw);
    a.bits = static_cast<int>(bits);
    a.size = static_cast<int>(size);
    for (uint32_t j = 0; j < ne; ++j) {
      std::string at, v;
      if (!get_str(b, at) || !get_str(b, v)) {
        return false;
      }
      a.entries.emplace_back(std::move(at), std::move(v));
    }
    tr.start_arrays.push_back(std::move(a));
  }
  return true;
}

// Inverse of put_cvc5_stats. ALL-OR-NOTHING: any short read returns false and
// leaves `st` default-constructed, so a truncated / older blob reads as "no cvc5
// query ran" (Cvc5_stats::empty()) instead of as a half-filled report that would
// be indistinguishable from real numbers.
bool get_cvc5_stats(std::string_view& b, Cvc5_stats& st) {
  Cvc5_stats t;
  uint32_t solvers = 0;
  if (!get_u32(b, solvers)) {
    return false;
  }
  t.solvers = static_cast<int32_t>(solvers);
  // Declaration order, mirroring put_cvc5_stats exactly.
  if (!get_i64(b, t.checks) || !get_i64(b, t.atoms) || !get_i64(b, t.input_atoms) || !get_i64(b, t.clause_literals) || !get_i64(b, t.conflicts)
      || !get_i64(b, t.decisions) || !get_i64(b, t.propagations) || !get_i64(b, t.restarts) || !get_i64(b, t.learnt_literals) || !get_i64(b, t.tot_literals)
      || !get_i64(b, t.max_literals) || !get_i64(b, t.theory_lemmas) || !get_i64(b, t.theory_conflicts) || !get_i64(b, t.resource_units)
      || !get_i64(b, t.total_ms) || !get_i64(b, t.cnf_ms) || !get_i64(b, t.theory_check_ms)) {
    return false;
  }
  if (b.empty()) {
    return false;
  }
  t.deep_active = b.front() != 0;
  b.remove_prefix(1);
  if (!get_i64(b, t.deep_clauses)) {
    return false;
  }
  auto get_smap = [&b](std::map<std::string, uint64_t>& m) {
    uint32_t n = 0;
    if (!get_u32(b, n)) {
      return false;
    }
    for (uint32_t i = 0; i < n; ++i) {
      std::string k;
      uint64_t v = 0;
      if (!get_str(b, k) || !get_u64(b, v)) {
        return false;
      }
      m.emplace(std::move(k), v);
    }
    return true;
  };
  if (!get_smap(t.lemma_kinds) || !get_smap(t.resource_steps)) {
    return false;
  }
  uint32_t nw = 0;
  if (!get_u32(b, nw)) {
    return false;
  }
  for (uint32_t i = 0; i < nw; ++i) {
    uint64_t k = 0, v = 0;
    if (!get_u64(b, k) || !get_u64(b, v)) {
      return false;
    }
    t.clause_widths.emplace(k, v);
  }
  if (!get_smap(t.deep_lemma_kinds)) {
    return false;
  }
  st = std::move(t);
  return true;
}

bool deserialize_result(std::string_view b, Query_result& r) {
  if (b.empty()) {
    return false;
  }
  auto v = static_cast<uint8_t>(b.front());
  b.remove_prefix(1);
  if (v > static_cast<uint8_t>(Verdict::Undecided)) {
    return false;
  }
  r.verdict = static_cast<Verdict>(v);
  if (!get_str(b, r.witness) || !get_str(b, r.detail) || !get_str(b, r.engine)) {
    return false;
  }
  int64_t ms = 0;
  if (b.size() < sizeof ms) {
    return false;
  }
  std::memcpy(&ms, b.data(), sizeof ms);
  b.remove_prefix(sizeof ms);
  r.elapsed_work = ms;
  uint32_t n = 0;
  if (!get_u32(b, n)) {
    return false;
  }
  r.unmatched_ref.clear();
  for (uint32_t i = 0; i < n; ++i) {
    std::string s;
    if (!get_str(b, s)) {
      return false;
    }
    r.unmatched_ref.push_back(std::move(s));
  }
  if (!get_u32(b, n)) {
    return false;
  }
  r.unmatched_impl.clear();
  for (uint32_t i = 0; i < n; ++i) {
    std::string s;
    if (!get_str(b, s)) {
      return false;
    }
    r.unmatched_impl.push_back(std::move(s));
  }
  uint32_t cs = 0, oc = 0, rh = 0;
  if (get_u32(b, cs)) {
    r.checked_steps = static_cast<int>(cs);
  }
  if (get_u32(b, oc)) {
    r.output_checks = static_cast<int>(oc);
  }
  if (get_u32(b, rh)) {
    r.reset_hold = static_cast<int>(rh);
  }
  // Structured witness trace (mirror serialize_result). Best-effort: an older /
  // truncated blob simply leaves the trace empty (the fields are optional), so a
  // truncated get_trace ends the parse right here.
  if (!get_trace(b, r.trace)) {
    return true;
  }
  (void)get_str(b, r.split_used);  // best-effort tail field (mirror serialize)
  uint32_t np = 0;
  if (!get_u32(b, np)) {
    return true;
  }
  r.uncertain_pairs_used.clear();
  for (uint32_t i = 0; i < np; ++i) {
    std::string rn, im;
    if (!get_str(b, rn) || !get_str(b, im)) {
      return true;
    }
    r.uncertain_pairs_used.emplace_back(std::move(rn), std::move(im));
  }
  uint32_t nc = 0;
  if (!get_u32(b, nc)) {
    return true;  // best-effort tail: an older/truncated blob simply has no cone digests
  }
  r.cone_proven.clear();
  for (uint32_t i = 0; i < nc; ++i) {
    std::string d;
    if (!get_str(b, d)) {
      return true;
    }
    r.cone_proven.push_back(std::move(d));
  }
  if (b.empty()) {
    return true;  // best-effort tail: older blob, no refusal flag
  }
  r.unsupported = b.front() != 0;
  b.remove_prefix(1);
  if (b.empty()) {
    return true;  // best-effort tail: older blob, no empty-miter flag
  }
  r.nothing_compared = b.front() != 0;
  b.remove_prefix(1);
  if (b.empty()) {
    return true;  // best-effort tail: older blob, no bounded flag
  }
  r.bounded = b.front() != 0;
  b.remove_prefix(1);
  // cvc5 statistics tail (mirror serialize_result). All-or-nothing inside
  // get_cvc5_stats: a truncated tail leaves Cvc5_stats{}, which reads as "no
  // cvc5 query ran" rather than as a half-filled report.
  if (!get_cvc5_stats(b, r.cvc5)) {
    return true;
  }
  uint32_t ncert = 0;
  if (!get_u32(b, ncert)) {
    return true;
  }
  r.loop_certificates.clear();
  for (uint32_t i = 0; i < ncert; ++i) {
    std::string certificate;
    if (!get_str(b, certificate)) {
      return true;
    }
    r.loop_certificates.push_back(std::move(certificate));
  }
  int64_t solve_work = 0;
  if (get_i64(b, solve_work)) {
    r.solve_work = solve_work;
  }
  if (!b.empty()) {
    r.packed_scalar_step_proven = b.front() != 0;
    b.remove_prefix(1);
  }
  if (!b.empty()) {
    r.packed_scalar_base_proven = b.front() != 0;
    b.remove_prefix(1);
  }
  (void)get_str(b, r.step_cex);  // best-effort tail (mirror serialize)
  if (b.size() >= 3) {
    const bool tested = b[0] != 0;
    const auto req = static_cast<unsigned char>(b[1]);
    const auto got = static_cast<unsigned char>(b[2]);
    b.remove_prefix(3);
    if (req > static_cast<unsigned char>(Effort::Verify) || got > static_cast<unsigned char>(Effort::Verify)) {
      return true;
    }
    Sample_report sampling;
    sampling.requested = static_cast<Effort>(req);
    sampling.reached = static_cast<Effort>(got);
    for (auto* value : {&sampling.vectors, &sampling.traces, &sampling.partial, &sampling.queries, &sampling.unknown, &sampling.watched, &sampling.leads,
                        &sampling.solve_us}) {
      int64_t decoded = 0;
      if (!get_i64(b, decoded) || decoded < 0) {
        return true;
      }
      *value = static_cast<uint64_t>(decoded);
    }
    r.sampling = sampling;
    r.tested = tested && sampling.passed();
  }
  uint32_t arm_count = 0;
  if (get_u32(b, arm_count) && arm_count <= 1024) {
    std::vector<Portfolio_arm_stats> arms;
    for (uint32_t i = 0; i < arm_count; ++i) {
      Portfolio_arm_stats arm;
      if (!get_str(b, arm.engine) || !get_str(b, arm.profile) || !get_str(b, arm.verdict) || !get_i64(b, arm.elapsed_work) || b.size() < 3) {
        return true;
      }
      arm.won = b[0] != 0;
      arm.killed = b[1] != 0;
      arm.queued = b[2] != 0;
      b.remove_prefix(3);
      arms.push_back(std::move(arm));
    }
    r.arms = std::move(arms);
  } else {
    return true;
  }
  if (!get_str(b, r.cause_detail)) {  // best-effort tail (mirror serialize)
    return true;
  }
  if (!b.empty()) {  // best-effort tail: the work-allowance exhaustion flags
    r.budget_killed = r.budget_killed || (static_cast<uint8_t>(b[0]) & 1) != 0;
    r.ind_budget_killed = r.ind_budget_killed || (static_cast<uint8_t>(b[0]) & 2) != 0;
  }
  return true;
}

// Verify_result wire codec (F3 verify strategy race). Mirrors serialize_result's
// native-endian POD layout: the aggregate verdict/detail/counters, then one
// record per Prop_result (kind/loc/msg/block, verdict byte, unbounded byte, the
// three cycle indices as u32 with -1 -> 0xffffffff, witness, structured trace).
std::string serialize_verify(const Verify_result& v) {
  std::string b;
  b.push_back(static_cast<char>(static_cast<uint8_t>(v.verdict)));
  put_str(b, v.detail);
  put_u32(b, static_cast<uint32_t>(v.checked_steps));
  put_u32(b, static_cast<uint32_t>(v.reset_hold));
  put_u32(b, static_cast<uint32_t>(v.max_history));
  put_u32(b, static_cast<uint32_t>(v.n_assumes));
  b.push_back(static_cast<char>(v.vacuous ? 1 : 0));
  b.push_back(static_cast<char>(v.reset_detected ? 1 : 0));
  int64_t ms = v.elapsed_work;
  b.append(reinterpret_cast<const char*>(&ms), sizeof ms);
  put_u32(b, static_cast<uint32_t>(v.props.size()));
  for (const auto& p : v.props) {
    put_str(b, p.kind);
    put_str(b, p.loc);
    put_str(b, p.msg);
    put_str(b, p.block);
    put_str(b, p.instance);
    put_str(b, p.aclass);
    // `scope` was missing since per-block assume scoping landed: without it the
    // parent of a forked run saw scope=="" for every obligation, so a block's
    // contradictory-assume attribution was reported as the DESIGN's.
    put_str(b, p.scope);
    b.push_back(static_cast<char>(static_cast<uint8_t>(p.verdict)));
    b.push_back(static_cast<char>(p.unbounded ? 1 : 0));
    put_u32(b, static_cast<uint32_t>(p.proven_to));
    put_u32(b, static_cast<uint32_t>(p.refuted_at));
    put_u32(b, static_cast<uint32_t>(p.undecided_at));
    int64_t sms = p.solve_work;
    b.append(reinterpret_cast<const char*>(&sms), sizeof sms);
    // R1 Phase 2 guard diagnostics. Inside the per-prop record (not a tail
    // flag): the records are length-prefixed as a group and followed by more
    // fields, so a per-record addition has to live here. Safe because this
    // codec is only ever a fork parent/child pair of ONE binary — but it is
    // exactly the trap the file's tail comments describe, so: a new
    // Prop_result field that is not added HERE is silently lost on the F3
    // strategy-race path and the parent sees the default.
    b.push_back(static_cast<char>(p.guarded ? 1 : 0));
    b.push_back(static_cast<char>(p.vacuous_guard ? 1 : 0));
    put_str(b, p.undecided_why);
    put_u32(b, static_cast<uint32_t>(p.cone_nodes));
    put_u32(b, static_cast<uint32_t>(p.cone_state));
    put_str(b, p.cone_digest);
    put_str(b, p.cone_key);
    b.push_back(static_cast<char>(p.cone_reused ? 1 : 0));
    put_str(b, p.reuse_by);
    put_u32(b, static_cast<uint32_t>(p.fp_assumes));
    b.push_back(static_cast<char>(p.fp_hold ? 1 : 0));
    put_str(b, p.twin_of);
    b.push_back(static_cast<char>(p.abc_unbounded ? 1 : 0));
    put_str(b, p.witness);
    put_trace(b, p.trace);
  }
  put_u32(b, static_cast<uint32_t>(v.budget_core.size()));
  for (int ix : v.budget_core) {
    put_u32(b, static_cast<uint32_t>(ix));
  }
  put_u32(b, static_cast<uint32_t>(v.mined.size()));
  for (const auto& m : v.mined) {
    put_str(b, m.pyrope);
    put_str(b, m.smt2);
    put_str(b, m.provenance);
    put_u32(b, static_cast<uint32_t>(m.keys.size()));
    for (const auto& k : m.keys) {
      put_str(b, k);
    }
    put_u32(b, static_cast<uint32_t>(m.targets.size()));
    for (int t : m.targets) {
      put_u32(b, static_cast<uint32_t>(t));
    }
    b.push_back(static_cast<char>(m.inductive ? 1 : 0));
  }
  // Refusal flags — the SAME trap serialize_result's tail
  // documents, and it was still live here: the F3 verify strategy race forks,
  // so a field missing from this codec is SILENTLY LOST and the parent sees
  // unsupported=false. Reproduced: `lhd formal verify latch_verify_hold.prp`
  // exited 0 "pass" on a design whose encoder REFUSED the Latch cell, and only
  // the non-forking paths (--workdir, lhd.incremental=false) told the truth.
  // Best-effort TAIL: an older/truncated blob leaves both false (prior behavior).
  b.push_back(static_cast<char>(v.unsupported ? 1 : 0));
  // Outcome qualifiers, one byte: bit 0 nothing_to_check (REFUTED-vacuous), bit 1
  // cex_free_box (a REFUTED-cex the simfail replay cannot drive). Same trap as
  // the refusal byte: lose them in the fork and the parent reports a vacuous run
  // as a full proof, or replays a trace that needs a free box output.
  b.push_back(static_cast<char>((v.nothing_to_check ? 1 : 0) | (v.cex_free_box ? 2 : 0)));
  // Soft-budget accounting tail. Same trap as every field above: the F3 verify
  // strategy race forks, so a counter missing here comes back ZERO in the parent
  // and the overrun report silently reads "0 units, 0 floored" on the default
  // (forking) path while being correct under --workdir.
  put_u32(b, static_cast<uint32_t>(v.budget_target_s));
  put_u32(b, static_cast<uint32_t>(v.budget_units));
  put_u32(b, static_cast<uint32_t>(v.budget_floored));
  put_u32(b, static_cast<uint32_t>(v.budget_floor_s));
  {
    int64_t bs = v.budget_spent_ms;
    b.append(reinterpret_cast<const char*>(&bs), sizeof bs);
  }
  // `vacuous_scopes` names WHICH scope was contradictory. `vacuous` (the
  // roll-up) was already serialized, so without this the parent knew a scope was
  // contradictory but not which one, and both the per-obligation "assume set of
  // block 'B' is contradictory" reason and the hard error's block name fell back
  // to blaming the design as a whole.
  put_u32(b, static_cast<uint32_t>(v.vacuous_scopes.size()));
  for (const auto& sc : v.vacuous_scopes) {
    put_str(b, sc);
  }
  // cvc5 solve statistics (lhd.stats) — TAIL, same trap as every field above:
  // the F3 verify strategy race forks, so a stats struct missing here comes back
  // ALL ZEROS in the parent and `--stats` silently prints a wall of zeros on the
  // default (forking) path while being correct under --workdir.
  put_cvc5_stats(b, v.cvc5);
  return b;
}

bool deserialize_verify(std::string_view b, Verify_result& v) {
  if (b.empty()) {
    return false;
  }
  auto vv = static_cast<uint8_t>(b.front());
  b.remove_prefix(1);
  if (vv > static_cast<uint8_t>(Verdict::Undecided)) {
    return false;
  }
  v.verdict = static_cast<Verdict>(vv);
  if (!get_str(b, v.detail)) {
    return false;
  }
  uint32_t cs = 0, rh = 0, mh = 0, na = 0;
  if (!get_u32(b, cs) || !get_u32(b, rh) || !get_u32(b, mh) || !get_u32(b, na)) {
    return false;
  }
  v.checked_steps = static_cast<int>(cs);
  v.reset_hold = static_cast<int>(rh);
  v.max_history = static_cast<int>(mh);
  v.n_assumes = static_cast<int>(na);
  if (b.empty()) {
    return false;
  }
  v.vacuous = b.front() != 0;
  b.remove_prefix(1);
  if (b.empty()) {
    return false;
  }
  v.reset_detected = b.front() != 0;
  b.remove_prefix(1);
  int64_t ms = 0;
  if (b.size() < sizeof ms) {
    return false;
  }
  std::memcpy(&ms, b.data(), sizeof ms);
  b.remove_prefix(sizeof ms);
  v.elapsed_work = ms;
  uint32_t np = 0;
  if (!get_u32(b, np)) {
    return false;
  }
  v.props.clear();
  for (uint32_t i = 0; i < np; ++i) {
    Prop_result p;
    if (!get_str(b, p.kind) || !get_str(b, p.loc) || !get_str(b, p.msg) || !get_str(b, p.block) || !get_str(b, p.instance) || !get_str(b, p.aclass)
        || !get_str(b, p.scope)) {
      return false;
    }
    if (b.empty()) {
      return false;
    }
    auto pv = static_cast<uint8_t>(b.front());
    b.remove_prefix(1);
    if (pv > static_cast<uint8_t>(Verdict::Undecided)) {
      return false;
    }
    p.verdict = static_cast<Verdict>(pv);
    if (b.empty()) {
      return false;
    }
    p.unbounded = b.front() != 0;
    b.remove_prefix(1);
    uint32_t pt = 0, ra = 0, ua = 0;
    if (!get_u32(b, pt) || !get_u32(b, ra) || !get_u32(b, ua)) {
      return false;
    }
    p.proven_to = static_cast<int>(pt);  // 0xffffffff -> -1 round-trips
    p.refuted_at = static_cast<int>(ra);
    p.undecided_at = static_cast<int>(ua);
    int64_t sms = 0;
    if (b.size() < sizeof sms) {
      return false;
    }
    std::memcpy(&sms, b.data(), sizeof sms);
    b.remove_prefix(sizeof sms);
    p.solve_work = sms;
    if (b.size() < 2) {
      return false;
    }
    p.guarded = b.front() != 0;
    b.remove_prefix(1);
    p.vacuous_guard = b.front() != 0;
    b.remove_prefix(1);
    uint32_t cn = 0, cst = 0;
    if (!get_str(b, p.undecided_why) || !get_u32(b, cn) || !get_u32(b, cst)) {
      return false;
    }
    p.cone_nodes = static_cast<int>(cn);  // 0xffffffff -> -1 round-trips
    p.cone_state = static_cast<int>(cst);
    if (!get_str(b, p.cone_digest) || !get_str(b, p.cone_key) || b.empty()) {
      return false;
    }
    p.cone_reused = b.front() != 0;
    b.remove_prefix(1);
    uint32_t fpa = 0;
    if (!get_str(b, p.reuse_by) || !get_u32(b, fpa) || b.empty()) {
      return false;
    }
    p.fp_assumes = static_cast<int>(fpa);  // 0xffffffff -> -1 round-trips
    p.fp_hold = b.front() != 0;
    b.remove_prefix(1);
    if (!get_str(b, p.twin_of) || b.empty()) {
      return false;
    }
    p.abc_unbounded = b.front() != 0;
    b.remove_prefix(1);
    if (!get_str(b, p.witness) || !get_trace(b, p.trace)) {
      return false;
    }
    v.props.push_back(std::move(p));
  }
  uint32_t ntc = 0;
  if (!get_u32(b, ntc)) {
    return false;
  }
  v.budget_core.clear();
  for (uint32_t i = 0; i < ntc; ++i) {
    uint32_t ix = 0;
    if (!get_u32(b, ix)) {
      return false;
    }
    v.budget_core.push_back(static_cast<int>(ix));
  }
  uint32_t nmi = 0;
  if (!get_u32(b, nmi)) {
    return false;
  }
  v.mined.clear();
  for (uint32_t i = 0; i < nmi; ++i) {
    Verify_result::Mined_invariant m;
    if (!get_str(b, m.pyrope) || !get_str(b, m.smt2) || !get_str(b, m.provenance)) {
      return false;
    }
    uint32_t nk = 0;
    if (!get_u32(b, nk)) {
      return false;
    }
    for (uint32_t k = 0; k < nk; ++k) {
      std::string s;
      if (!get_str(b, s)) {
        return false;
      }
      m.keys.push_back(std::move(s));
    }
    uint32_t nt = 0;
    if (!get_u32(b, nt)) {
      return false;
    }
    for (uint32_t t = 0; t < nt; ++t) {
      uint32_t ix = 0;
      if (!get_u32(b, ix)) {
        return false;
      }
      m.targets.push_back(static_cast<int>(ix));
    }
    if (b.empty()) {
      return false;
    }
    m.inductive = b.front() != 0;
    b.remove_prefix(1);
    v.mined.push_back(std::move(m));
  }
  // Refusal-flag tail (mirror serialize_verify). Best-effort: absent => false.
  if (b.empty()) {
    return true;
  }
  v.unsupported = b.front() != 0;
  b.remove_prefix(1);
  if (b.empty()) {
    return true;
  }
  v.nothing_to_check = (b.front() & 1) != 0;
  v.cex_free_box = (b.front() & 2) != 0;
  b.remove_prefix(1);
  // Soft-budget accounting tail (mirror serialize_verify). All-or-nothing: a
  // partial tail leaves the counters at 0, which reads as "no budget in force"
  // rather than as a bogus half-report.
  uint32_t bt = 0, bu = 0, bf = 0, bfs = 0;
  if (!get_u32(b, bt) || !get_u32(b, bu) || !get_u32(b, bf) || !get_u32(b, bfs)) {
    return true;
  }
  int64_t bs = 0;
  if (b.size() < sizeof bs) {
    return true;
  }
  std::memcpy(&bs, b.data(), sizeof bs);
  b.remove_prefix(sizeof bs);
  v.budget_target_s = static_cast<int>(bt);
  v.budget_units = static_cast<int>(bu);
  v.budget_floored = static_cast<int>(bf);
  v.budget_floor_s = static_cast<int>(bfs);
  v.budget_spent_ms = bs;
  uint32_t nvs = 0;
  if (!get_u32(b, nvs)) {
    return true;
  }
  v.vacuous_scopes.clear();
  for (uint32_t i = 0; i < nvs; ++i) {
    std::string sc;
    if (!get_str(b, sc)) {
      return true;
    }
    v.vacuous_scopes.push_back(std::move(sc));
  }
  // cvc5 statistics tail (mirror serialize_verify). All-or-nothing: a truncated
  // tail leaves Cvc5_stats{} == "no cvc5 query ran".
  (void)get_cvc5_stats(b, v.cvc5);
  return true;
}

// Length-framing for a worker's serialized result.
//
// Both result codecs below are deliberately TAIL-TOLERANT: a short blob stops
// the parse and returns success, so trailing fields keep their defaults.  That
// is the right rule for a field this build simply never wrote -- but it is the
// WRONG rule for a blob the pipe truncated, because the trailing fields are
// exactly the soundness qualifiers (`bounded`, `unsupported`,
// `nothing_compared`), and their defaults all read as "nothing to worry about".
// A child SIGKILLed by the wall backstop or the RLIMIT_AS share, or a
// `write_all` that gave up on a short write, could therefore hand the parent an
// UNBOUNDED Proven for a bounded claim.
//
// Frame the payload with its byte length so truncation is a parse FAILURE, which
// every caller already routes to "worker produced no result" -> Unknown.
}  // namespace

std::string frame_blob(std::string_view payload) {
  const uint64_t n = payload.size();
  std::string b(reinterpret_cast<const char*>(&n), sizeof n);
  b.append(payload);
  return b;
}

// Returns false for a short header, a short payload, or trailing garbage -- any
// frame that is not byte-exact is no result at all.
bool unframe_blob(std::string_view b, std::string_view& payload) {
  uint64_t n = 0;
  if (b.size() < sizeof n) {
    return false;
  }
  std::memcpy(&n, b.data(), sizeof n);
  b.remove_prefix(sizeof n);
  if (b.size() != n) {
    return false;
  }
  payload = b;
  return true;
}

// Retired (owner rule 2026-12-02): no racer is killed at a wall deadline any
// more; each is bounded by its deterministic work allowance and the process
// watchdog (formal.watchdog_s) catches a hang by FAILING the run. Both return 0
// ("no deadline") for the callers' fork_race signature.
long long race_deadline_ms(const Lec_options&) { return 0; }

long long verify_race_deadline_ms(const Lec_options&, int) { return 0; }

namespace {

long long now_ms(livehd::work_clock::time_point t0) { return std::chrono::duration_cast<std::chrono::milliseconds>(livehd::work_clock::now() - t0).count(); }

// One attempt's verdict as a word for the engine's own detail text and the
// --stats arm table: Proven / Refuted / TESTED, or an undecided attempt's
// INTERNAL cause (TIMEOUT, UNSUPPORTED, UNEXPLAINED, ...) -- "unknown" names
// nothing. The cause words are not classifier keywords, so embedding them in a
// detail never changes how that detail classifies.
std::string vname(const Query_result& r) {
  if (r.verdict == Verdict::Proven) {
    return "Proven";
  }
  if (r.verdict == Verdict::Refuted) {
    return "Refuted";
  }
  if (r.tested) {
    return "TESTED";
  }
  return std::string{undecided_cause(r.cause_detail.empty() ? r.detail : r.cause_detail, r.unsupported).word};
}

// The fork-per-method race harness (Race_result / fork_race) lives in
// fork_race.hpp so its wall-deadline path has a direct unit test.

}  // namespace

// The undecided attempt whose cause DECIDES a portfolio's (or an ind|bmc
// ladder's) top-level outcome -- owner ruling 2026-10-14. Each attempt is
// classified as under engine=auto. An attempt that only says its own engine
// "cannot check this functionality" (cvc5 INCOMPLETE, an induction step CEX that
// may be unreachable, an incomplete state correspondence for induction) is an
// ARM-LEVEL inability: it yields to any other attempt's cause, so one engine
// that cannot check the logic plus another that timed out is TIMEOUT-budget, and
// only when every attempt says it is the result REFUTED-unsupported. Among the
// rest a design-level refusal (the encoder cannot model the design: no engine
// and no amount of time can check it) wins, then a memory or time limit: an
// undecided-by-time result is TIMEOUT-budget, never REFUTED-unexplained (owner
// ruling 2026-10-15), even when another arm crashed or gave up without a
// reason -- more time on the limited arm could still decide, and the crash
// stays in the detail. Only without any such limit does the most severe
// remaining outcome (an unchecked or unexplained give-up) decide. A time or
// memory limit never hides another arm's contradictory assumptions (below).
// Attempts that settled (Proven / Refuted) are not candidates. An
// attempt that found the active assume set CONTRADICTORY is itself an answer
// (REFUTED-vacuous: it can prune away a real counterexample, final owner ruling 2026-10-14), so it
// decides ahead of any other arm's limit. Returns an index into `legs`, or -1
// when no attempt is undecided.
int deciding_attempt(const std::vector<const Query_result*>& legs) {
  auto cause_of = [](const Query_result& r) -> std::string_view { return r.cause_detail.empty() ? r.detail : r.cause_detail; };
  for (size_t i = 0; i < legs.size(); ++i) {
    const auto& leg = *legs[i];
    if (leg.verdict == Verdict::Undecided && !leg.unsupported && undecided_outcome(cause_of(leg), false, false) == Outcome::Refuted_vacuous) {
      return static_cast<int>(i);
    }
  }
  auto inability = [&](const Query_result& r) {
    return !r.unsupported && cause_of(r).find("cannot check this functionality") != std::string_view::npos
           && undecided_outcome(cause_of(r), false, false) == Outcome::Refuted_unsupported;
  };
  bool any_able = false;
  for (const auto* leg : legs) {
    any_able = any_able || (leg->verdict == Verdict::Undecided && !inability(*leg));
  }
  auto precedence = [&](Outcome o, const Query_result& leg) {
    if (o == Outcome::Refuted_unsupported && !inability(leg)) {
      return 300;  // design-level refusal
    }
    if (o == Outcome::Timeout_memory) {
      return 250;
    }
    if (o == Outcome::Timeout_budget) {
      return 240;
    }
    return outcome_rank(o);
  };
  int best = -1, best_p = 0;
  for (size_t i = 0; i < legs.size(); ++i) {
    const auto& leg = *legs[i];
    if (leg.verdict != Verdict::Undecided || (any_able && inability(leg))) {
      continue;
    }
    const int p = precedence(undecided_outcome(cause_of(leg), leg.unsupported, false), leg);
    if (best < 0 || p > best_p) {
      best = static_cast<int>(i);
      best_p = p;
    }
  }
  return best;
}

namespace {

// Build the undecided result from two completed engine results. Neither was
// trustworthy here (no BMC-Refuted, no inductive-Proven, no bounded BMC pass).
//
// The VERDICT stays Undecided -- an inductive Refute is genuinely undecided,
// because its step case starts from an ARBITRARY equal state that may be
// unreachable from reset (k-induction incompleteness), so it is not a disproof
// and must never be reported as Refuted. Its CEX rides `step_cex` (and
// `witness`) as a lead for the reader; the top-level outcome comes from the
// deciding attempt (deciding_attempt), normally the bmc leg's own cause: a
// TIMEOUT stays TIMEOUT-budget, the induction leg's "cannot check this
// functionality" only says induction alone cannot settle it.
Query_result make_undecided(const Query_result& ind, const Query_result& bmc, const Lec_options& opts, long long total_ms) {
  Query_result r;
  r.verdict = Verdict::Undecided;
  r.engine = "auto(ind|bmc)";
  r.elapsed_work = total_ms;
  r.solve_work = ind.solve_work + bmc.solve_work;
  // Both engines share ONE encoder, so a refusal on either leg means the design
  // was never encoded -- carry it so the CLI reports REFUTED-unsupported (M0).
  r.unsupported = ind.unsupported || bmc.unsupported;
  // Both legs also share the miter, so "nothing to compare" is a property of the
  // DESIGN PAIR, not of an engine. Require both legs to agree: if either one
  // found a comparison to run, the miter was not empty.
  r.nothing_compared = ind.nothing_compared && bmc.nothing_compared;
  // Either leg killed at the race's wall deadline: the run already spent its
  // wall budget, so drivers must not re-solve it (Query_result::budget_killed).
  r.budget_killed = ind.budget_killed || bmc.budget_killed;
  // The int-blast retry re-solves ind's give-up, so it keys on the ind leg only.
  r.ind_budget_killed = ind.budget_killed || ind.ind_budget_killed;
  // A sub-millisecond-to-low-ms undecided leg is almost never the solver
  // genuinely giving up -- it's usually a structural encode failure (unsupported
  // op, an unresolved combinational-cycle-looking operand) or a now-caught
  // engine exception (see safe_prove_equal). Surface that reason instead of just
  // the timing, or a fast give-up looks identical to (and is easily mistaken
  // for) a hard query the solver actually spent its budget on.
  auto reason = [](const Query_result& e) -> std::string {
    if (e.verdict == Verdict::Undecided && !e.detail.empty()) {
      return " [" + e.detail + "]";
    }
    return "";
  };
  std::string d = "auto: ind=" + vname(ind) + "(" + std::to_string(ind.elapsed_work) + "ms)" + reason(ind);
  if (ind.verdict == Verdict::Refuted) {
    d += " [single-step CEX -- may be an UNREACHABLE step-case, so NOT a disproof (the result stays undecided) and bmc "
         "could not clear it either; a lead to investigate: "
         + (ind.witness.empty() ? std::string("(no witness)") : ind.witness) + "]";
  }
  d += ", bmc=" + vname(bmc) + "(" + std::to_string(bmc.elapsed_work) + "ms)" + reason(bmc);
  if (bmc.verdict == Verdict::Proven) {
    d += " [no CEX up to bound " + std::to_string(opts.bound) + " but nothing compared -- not a proof]";
  }
  r.detail = d;
  // The deciding leg's own detail classifies the outcome (Query_result::cause_detail).
  if (const int k = deciding_attempt({&ind, &bmc}); k >= 0) {
    const Query_result& leg = k == 0 ? ind : bmc;
    r.cause_detail = std::string{"auto: "} + (k == 0 ? "ind: " : "bmc: ") + (leg.cause_detail.empty() ? leg.detail : leg.cause_detail);
  }
  // No bmc guard is needed here: every caller runs try_bounded_proven (and the
  // bmc-Refuted trust rule) BEFORE this, so a bmc that settled the query never
  // reaches make_undecided. A bmc-Proven that DOES reach here is therefore
  // vacuous (output_checks<=0 -- it compared nothing).
  if (ind.verdict == Verdict::Refuted && !ind.witness.empty()) {
    r.witness = ind.witness;
  }
  if (ind.verdict != Verdict::Proven && !ind.witness.empty()) {
    r.step_cex = ind.witness;
  }
  // Propagate the best-available correspondence info for iteration (not a witness).
  const Query_result& src = (!ind.unmatched_ref.empty() || !ind.unmatched_impl.empty()) ? ind : bmc;
  r.unmatched_ref = src.unmatched_ref;
  r.unmatched_impl = src.unmatched_impl;
  // `r` is a FRESH result, so both legs' cvc5 accounting would be thrown away
  // here -- and both legs really did burn that CPU (the `solvers` count is what
  // discloses that two ran). Sum them; every auto ladder funnels through this.
  r.cvc5 = ind.cvc5;
  r.cvc5 += bmc.cvc5;
  return r;
}

// Bounded-BMC PASS policy: a BMC that found no CEX up to the bound AND actually
// compared outputs is a BOUNDED proof — `auto` reports it as PROVEN (clearly
// labelled bounded), not inconclusive. Deeper-than-bound cycles are out of scope
// by design. An inductive FULL proof, if found,
// already won earlier in the race; this is the fallback when ind is Unknown.
bool try_bounded_proven(const Query_result& bmc, Query_result& out, const Query_result* ind = nullptr) {
  if (bmc.verdict != Verdict::Proven || bmc.output_checks <= 0) {
    return false;  // Unknown, or vacuous (no outputs compared) -> not a PASS
  }
  out = bmc;
  if (ind != nullptr && ind->verdict == Verdict::Undecided && !ind->witness.empty()) {
    out.step_cex = ind->witness;  // why the proof stopped at the bound (see Query_result::step_cex)
  }
  out.engine = "bmc";
  out.bounded = true;  // qualifier: the CLI reports PROVEN-bounded(checked_steps)
  out.detail  = "auto: bmc BOUNDED-Proven (no CEX up to bound " + std::to_string(bmc.checked_steps) + ", "
             + std::to_string(bmc.output_checks) + " output checks; a bounded proof — "
               "cycles beyond the bound are unproven); "
             + bmc.detail;
  return true;
}

bool try_packed_scalar_proven(const Query_result& ind, const Query_result& bmc, Query_result& out) {
  if (!ind.packed_scalar_step_proven || !bmc.packed_scalar_base_proven || bmc.verdict != Verdict::Proven || bmc.output_checks <= 0) {
    return false;
  }
  out = ind;
  out.verdict = Verdict::Proven;
  out.bounded = false;
  out.engine = "ind+bmc-base";
  out.packed_scalar_base_proven = true;
  out.detail
      = "auto: PROVEN by packed/scalar relation (BMC from reset establishes the base; induction preserves the relation and "
        "all outputs); "
        + ind.detail + "; base: " + bmc.detail;
  return true;
}

// Run one engine, converting any escaping C++ exception (e.g. a cvc5 API
// exception from a malformed term — see the seed_state width-fit fix above)
// into a clearly-tagged Unknown result instead of letting it propagate and
// kill the (forked-child or sequential-fallback) process. The tag lets a human
// or the verification harness distinguish "engine genuinely couldn't decide"
// from "the encoder crashed" even though both currently surface as Unknown.
Query_result safe_prove_equal(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  try {
    return prove_equal(ref, impl, opts, sub_lib);
  } catch (const std::bad_alloc& e) {
    // The encoder unwound above; a worker still holds its solver (Query_terms). Should this small result not fit, the worker exits with
    // kChildExitBadAlloc, which is out of memory too.
    Query_result r;
    r.verdict = Verdict::Undecided;
    r.engine = opts.engine;
    r.detail = out_of_memory_detail("the " + opts.engine + " engine", e.what());
    return r;
  } catch (const std::exception& e) {
    Query_result r;
    r.verdict = Verdict::Undecided;
    r.detail = "ENGINE CRASH (" + opts.engine + "): " + e.what();
    return r;
  } catch (...) {
    Query_result r;
    r.verdict = Verdict::Undecided;
    r.detail = "ENGINE CRASH (" + opts.engine + "): a non-std C++ exception";
    return r;
  }
}

// Once the transition relation is inductive, one reset-reachable state is
// sufficient for its base. Try a short independent BMC base before spending
// the user's full exploration window. Only the combined proof is unbounded;
// a short bounded result by itself never changes the verdict policy.
Query_result finish_packed_base(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, Query_result ind,
                                const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  if (!ind.packed_scalar_step_proven || opts.bound <= 1) {
    return ind;
  }
  Lec_options base = opts;
  base.engine = "bmc";
  base.bound = 1;
  base.second_reset = false;  // the base is a state that the first reset reaches
  auto bmc = safe_prove_equal(ref, impl, base, sub_lib);
  Query_result proof;
  if (try_packed_scalar_proven(ind, bmc, proof)) {
    ind = std::move(proof);
  }
  ind.cvc5 += bmc.cvc5;
  ind.solve_work += bmc.solve_work;
  return ind;
}

// Hierarchical workers run one engine at a time, so induction must yield before
// the command's backstop consumes BMC's opportunity. Each leg has its own fresh
// process and parent-enforced deadline; an uninterruptible solver call cannot
// prevent the other leg from running. At most one solver is active per job.
bool graph_is_combinational(hhds::Graph* g, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib, absl::flat_hash_set<hhds::Graph*>& seen);

Query_result run_auto_sequential(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  const auto t0 = livehd::work_clock::now();
  absl::flat_hash_set<hhds::Graph*> seen;
  const bool combinational = graph_is_combinational(ref, sub_lib, seen) && graph_is_combinational(impl, sub_lib, seen);
  const bool split_budget = !combinational && opts.work_budget > 0 && opts.compile_resource_limit == 0;
  const long long wall_ms = 0;  // no leg is killed at a wall time (owner rule 2026-12-02): work budgets only
  auto run_leg = [&](Lec_options o, int id, long long deadline_ms) {
    o.partitions = 1;
    o._preferred_engine.clear();
    auto run = [&](int) {
      auto r = safe_prove_equal(ref, impl, o, sub_lib);
      if (id == 0 && !combinational) {
        r = finish_packed_base(ref, impl, o, std::move(r), sub_lib);
      }
      return r;
    };
    const auto leg_start = livehd::work_clock::now();
    auto race = fork_race<Query_result>(1, run, serialize_result, deserialize_result, [](int, const Query_result&) { return false; }, deadline_ms, id);
    Query_result r;
    if (!race.forked) {
      // Fork failure: keep the divided solver limits and trust policy. There
      // is no parent that can preempt a solver running in this process.
      r = run(0);
    } else if (!race.done[0] || race.results[0].detail.empty()) {
      r.detail = o.engine + " worker terminated without a result" + (race.death[0].empty() ? std::string{} : ": " + race.death[0]);
    } else {
      r = std::move(race.results[0]);
    }
    r.engine = o.engine;
    r.elapsed_work = now_ms(leg_start);
    return r;
  };
  Lec_options oi = opts;
  oi.engine = "ind";
  if (split_budget) {
    oi.work_budget = opts._bmc_reserved_work > 0 ? std::max(0, opts.work_budget - opts._bmc_reserved_work) : std::max(1, opts.work_budget / 2);
  }
  Query_result ri;
  if (split_budget && oi.work_budget == 0) {
    ri.engine = "ind";
    ri.elapsed_work = 0;
    ri.detail = "induction share of formal.work_budget spent by the collapsed attempt; reserved budget goes directly to BMC";
  } else {
    const long long ind_wall_ms = wall_ms > 0 && split_budget ? std::max(1LL, wall_ms * oi.work_budget / std::max(2, opts.work_budget)) : wall_ms;
    ri = run_leg(oi, 0, ind_wall_ms);
  }
  const std::string policy = split_budget ? "auto(seq, 50/50 ind/BMC budget): " : "auto(seq): ";
  if (ri.verdict == Verdict::Proven || (combinational && ri.verdict == Verdict::Refuted)) {
    ri.detail = policy + ri.detail;
    return ri;
  }
  if (combinational) {
    // BMC repeats the same stateless miter; it adds no reachability information.
    ri.detail = policy + "combinational (bmc skipped); " + ri.detail;
    return ri;
  }
  Lec_options ob = opts;
  ob.engine = "bmc";
  if (split_budget) {
    // A killed induction leg spent its allocation, even though it could not
    // serialize solver accounting. Otherwise transfer unused solver time, but
    // always preserve BMC's half against induction's min_work floor.
    const long long spent_s = ri.budget_killed ? oi.work_budget : (ri.solve_work + 999) / 1000;
    const long long reserved_s = std::max(1, opts.work_budget - oi.work_budget);
    ob.work_budget = static_cast<int>(std::max(reserved_s, static_cast<long long>(opts.work_budget) - spent_s));
  }
  auto rb = run_leg(ob, 1, wall_ms > 0 ? std::max(1LL, wall_ms - now_ms(t0)) : 0);
  auto finish = [&](Query_result r) {
    r.elapsed_work = now_ms(t0);
    r.cvc5 += ri.cvc5;
    r.solve_work += ri.solve_work;
    r.detail = policy + r.detail + "; induction attempt: " + ri.detail;
    return r;
  };
  if (rb.verdict == Verdict::Refuted) {
    return finish(std::move(rb));
  }
  Query_result ps;
  if (try_packed_scalar_proven(ri, rb, ps)) {
    ps.elapsed_work = now_ms(t0);
    ps.cvc5 += rb.cvc5;
    ps.solve_work += rb.solve_work;
    ps.detail = policy + ps.detail;
    return ps;
  }
  Query_result bp;
  if (try_bounded_proven(rb, bp, &ri)) {
    return finish(std::move(bp));
  }
  auto inc = make_undecided(ri, rb, opts, now_ms(t0));
  inc.detail = policy + inc.detail;
  return inc;
}

// A LEC pair is "combinational" when neither design — nor any descended sub-body
// or sub_lib-resolved def — holds a state cell (Flop/Fflop/Latch/Memory). For
// such a pair BMC has nothing to unroll (its N-cycle unroll would just re-bit-
// blast the same combinational miter N times) and the inductive miter degenerates
// to plain combinational equivalence, which is COMPLETE (no unreachable-state
// spurious CEX, since there is no state). So the `auto` portfolio can skip the
// bmc racer — and the fork — entirely. Conservative: a Sub we cannot resolve to a
// body (a true blackbox that could hide state) forces the full portfolio.
bool graph_is_combinational(hhds::Graph* g, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib, absl::flat_hash_set<hhds::Graph*>& seen) {
  if (g == nullptr || !seen.insert(g).second) {
    return true;  // null / already-verified body (a real hw hierarchy is a finite DAG)
  }
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {  // single level; Sub bodies are descended explicitly below
    auto op = graph_util::type_op_of(node);
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch || op == Ntype_op::Memory) {
      return false;
    }
    if (op != Ntype_op::Sub) {
      continue;
    }
    auto sg = node.get_subnode_graph();           // shared_ptr; keep alive across the recursion
    hhds::Graph* body = sg ? sg.get() : nullptr;  // inlined body, if any
    if (body == nullptr && sub_lib != nullptr) {  // else the sub_lib-resolved def
      if (auto it = sub_lib->find(node.get_subnode_gid()); it != sub_lib->end()) {
        body = it->second;
      }
    }
    if (body == nullptr || !graph_is_combinational(body, sub_lib, seen)) {
      return false;  // blackbox we cannot prove combinational -> keep the full portfolio
    }
  }
  return true;
}

// ── formal.split=auto: pick a control input to case-split on ────────────────────
// The hardness of a combinational miter is dominated by WIDE operators whose
// control operand is input-VARIABLE (a variable barrel shift's amount, a mux
// selector). Fixing that control input to a constant collapses the operator
// (cvc5 folds a constant-amount shift to a static slice). So the best split
// signal is the small-width primary input that (transitively) feeds the widest
// such control pins — a structural backdoor. Returns {name,width}; name empty if
// no enumerable candidate (caller falls back to a single monolithic ind query).
struct Split_pick {
  std::string name;
  int width = 0;
};

Split_pick pick_split_signal(hhds::Graph* g, const std::string& requested, int enum_cap_bits) {
  auto gio = g->get_io();
  absl::flat_hash_map<std::string, int> in_w;  // enumerable primary inputs -> width
  for (const auto& d : gio->get_input_pin_decls()) {
    int w = gu::real_width(g->get_input_pin(d.name), *gio, d.name);
    if (w >= 1 && w <= enum_cap_bits) {
      in_w[std::string(d.name)] = w;
    }
  }
  if (in_w.empty()) {
    return {};
  }
  // Explicit request: honor a named input if it is an enumerable primary input.
  if (!requested.empty() && requested != "auto" && requested != "none") {
    if (auto it = in_w.find(requested); it != in_w.end()) {
      return {it->first, it->second};
    }
    return {};
  }
  // auto: score each candidate by the weighted control fan-in it backs. Input
  // support is computed by a FORWARD pass over forward_class (topological order):
  // each node's cone-mask = OR of its input drivers' cones, seeding enumerable
  // graph-input drivers with their own candidate bit. This single topological
  // sweep is O(N): each node's cone is memoized in `cone` by nid and a driver's
  // source node is looked up there, never re-walked. (Historically this shape was
  // also FORCED because the in-edge reader on a get_master_node()-derived node
  // returned an empty range; hhds fixed that — see graph_test
  // test_get_master_node_edges — so a backward walk would now be correct, just
  // less efficient than this pass.)
  const bool dbg = livehd::debug::env<"LHD_LEC_SPLIT_LOG">() != nullptr;
  absl::flat_hash_map<std::string, long long> score;
  std::vector<std::string> cand;  // candidate index (bitmask, cap 64)
  absl::flat_hash_map<std::string, int> cand_idx;
  for (const auto& [nm, w] : in_w) {
    if (cand.size() < 64) {
      cand_idx[nm] = static_cast<int>(cand.size());
      cand.push_back(nm);
    }
  }
  // Classify a driver: >=0 enumerable-candidate bit; -1 wide/other input (a
  // leaf, no cone); -2 internal node output (recurse). pin_name_of resolves a
  // graph-input driver's port name directly (via the graph's IO maps).
  auto classify = [&](const hhds::Pin& dp) -> int {
    if (!graph_util::is_graph_input_pin(dp)) {
      return -2;
    }
    auto it = cand_idx.find(graph_util::pin_name_of(dp));
    return it == cand_idx.end() ? -1 : it->second;
  };
  auto cone_of = [&](const absl::flat_hash_map<uint64_t, uint64_t>& cone, const hhds::Pin& dp) -> uint64_t {
    int b = classify(dp);
    if (b >= 0) {
      return uint64_t{1} << b;
    }
    if (b == -2) {
      if (auto it = cone.find(static_cast<uint64_t>(dp.get_master_node().get_debug_nid())); it != cone.end()) {
        return it->second;
      }
    }
    return 0;
  };
  absl::flat_hash_map<uint64_t, uint64_t> cone;  // node nid -> candidate bitmask of its input cone
  long long dbg_nodes = 0, dbg_sra = 0, dbg_shl = 0, dbg_mux = 0, dbg_varctrl = 0;
  auto score_ctrl = [&](const hhds::Pin& ctrl, long long weight) {
    if (ctrl.is_invalid() || ctrl.is_const()) {
      return;
    }
    ++dbg_varctrl;
    uint64_t cm = cone_of(cone, ctrl);
    for (int i = 0; i < static_cast<int>(cand.size()); ++i) {
      if (cm & (uint64_t{1} << i)) {
        score[cand[i]] += weight;
      }
    }
  };
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    ++dbg_nodes;
    uint64_t m = 0;
    // Both branches walk inp_sorted_pins() -- SORTED because hhds keeps port 0
    // as the node itself, so the raw inp_pins() list would drop a banked cell's
    // first operand and lose port order. They differ in the driver reader: the
    // singular one is enough for an ordinary cell (one driver per sink pin),
    // while a COMPACT LOOP Sub needs the PLURAL get_driver_pins() because its
    // carry-in sink legitimately carries TWO drivers (the seed and its own
    // carry-out, meaning "the previous ordinal" -- pass/legalize.cpp's one
    // sanctioned exception), and get_driver_pin() would keep only one, silently
    // shrinking this cone.
    // ONE canonical form for every node. The plural reader costs nothing and
    // needs no invariant, whereas a `node.is_loop_subnode()` special case has to
    // be RIGHT about which nodes can carry two drivers -- and the singular arm
    // silently shrinks this cone whenever it is not.
    for (auto e_sink : node.inp_sorted_pins()) {
      for (auto e_drv : e_sink.get_driver_pins()) {
        m |= cone_of(cone, e_drv);
      }
    }
    cone[static_cast<uint64_t>(node.get_debug_nid())] = m;
    // The control driver's source node precedes `node` in topo order, so its cone
    // is already in the map — score it now.
    auto op = graph_util::type_op_of(node);
    if (op == Ntype_op::SRA || op == Ntype_op::SHL) {
      (op == Ntype_op::SRA) ? ++dbg_sra : ++dbg_shl;
      score_ctrl(graph_util::get_driver_of_sink_name(node, "b"), std::max(1, gu::real_width(node.get_driver_pin(0))));
    } else if (op == Ntype_op::Mux || op == Ntype_op::Hotmux) {
      ++dbg_mux;
      if (op == Ntype_op::Hotmux) {
        for (const auto& [control, value] : gu::hotmux_inputs(node).arms) {
          score_ctrl(control, std::max(1, gu::real_width(node.get_driver_pin(0))) / 2 + 1);
        }
      } else {
        score_ctrl(graph_util::get_driver_of_sink_name(node, "s"), std::max(1, gu::real_width(node.get_driver_pin(0))) / 2 + 1);
      }
    }
  }
  if (dbg) {
    std::fprintf(stderr, "[SPLIT] census nodes=%lld sra=%lld shl=%lld mux/hotmux=%lld var-ctrl=%lld ; scores:", dbg_nodes, dbg_sra, dbg_shl, dbg_mux,
                 dbg_varctrl);
    for (const auto& [n, s] : score) {
      std::fprintf(stderr, " %s=%lld", n.c_str(), static_cast<long long>(s));
    }
    std::fprintf(stderr, "\n");
  }
  // Deterministic argmax: highest score, tie -> smaller width -> name.
  std::vector<std::string> cands;
  cands.reserve(score.size());
  for (const auto& [nm, sc] : score) {
    (void)sc;
    cands.push_back(nm);
  }
  std::sort(cands.begin(), cands.end());
  std::string best;
  long long best_sc = 0;
  int best_w = 0;
  for (const auto& nm : cands) {
    long long sc = score[nm];
    int w = in_w[nm];
    if (sc > best_sc || (sc == best_sc && !best.empty() && w < best_w)) {
      best = nm;
      best_sc = sc;
      best_w = w;
    }
  }
  if (best.empty()) {
    return {};
  }
  return {best, best_w};
}

// ── formal.partitions: parallel input-space case-split ──────────────────────────
// Fork up to `opts.partitions` workers; each proves the miter UNSAT over a
// disjoint slice of the split signal's values (every value fully cofactored, so
// each cube is trivial). First worker to REFUTE wins (kill the rest); all workers
// Proven => Proven. Returns a sentinel (engine=="") when there is no good split,
// so the caller falls back to the single monolithic ind query. Combinational only
// (the caller gates on graph_is_combinational): a SAT cube is a genuine CEX.
uint64_t solver_job_units(hhds::Graph* ref, hhds::Graph* impl, int cycles = 1, const Lec_options* opts = nullptr,
                          const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib = nullptr) {
  uint64_t nodes = 0;
  for (auto* graph : {ref, impl}) {
    if (opts && sub_lib) {
      auto resolve = [sub_lib](hhds::Gid gid) {
        auto it = sub_lib->find(gid);
        return it == sub_lib->end() ? nullptr : it->second;
      };
      auto opaque
          = [opts](const hhds::Graph* child) { return std::find(opts->collapse.begin(), opts->collapse.end(), child->get_name()) != opts->collapse.end(); };
      nodes += livehd::graph_util::flat_node_count_pruned(graph, resolve, opaque);
      continue;
    }
    for ([[maybe_unused]] const auto& node : graph->body().nodes()) {
      ++nodes;
    }
  }
  return std::max<uint64_t>(1, nodes) * static_cast<uint64_t>(std::max(1, cycles));
}

Query_result run_case_split(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  constexpr int kEnumCapBits = 8;  // enumerate at most 2^8 = 256 selector values
  Query_result none;
  none.engine = "";  // sentinel: caller falls back
  none.verdict = Verdict::Undecided;

  Split_pick pick = pick_split_signal(ref, opts.split, kEnumCapBits);
  if (pick.name.empty() || pick.width < 1 || pick.width > kEnumCapBits) {
    return none;
  }
  const uint64_t nvals = uint64_t{1} << pick.width;
  const int nworkers = static_cast<int>(std::min<uint64_t>(static_cast<uint64_t>(std::max(2, opts.partitions)), nvals));
  auto t0 = livehd::work_clock::now();

  // Round-robin the selector values across workers (load balance).
  std::vector<std::vector<uint64_t>> slices(nworkers);
  for (uint64_t v = 0; v < nvals; ++v) {
    slices[v % nworkers].push_back(v);
  }

  // Per-cube solve cap: a cube whose selector value folds the datapath is trivial
  // (ms), so a short cap costs nothing on a GOOD pick but makes a mis-pick (a
  // selector that does not fold the hard operator) fail fast -> worker Unknown ->
  // monolithic fallback, instead of grinding the full formal.work_budget per cube.
  const int kCubeTimeout = (opts.work_budget > 0 && opts.work_budget < 30) ? opts.work_budget : 30;

  auto run_seq = [&]() -> Query_result {  // fork-failure fallback: one in-process sweep
    Lec_options o = opts;
    o.engine = "ind";
    o.work_budget = kCubeTimeout;
    o._split_name = pick.name;
    o._split_values.clear();
    for (uint64_t v = 0; v < nvals; ++v) {
      o._split_values.push_back(v);
    }
    Query_result r = safe_prove_equal(ref, impl, o, sub_lib);
    r.engine = "casesplit";
    r.split_used = pick.name;
    r.elapsed_work = now_ms(t0);
    r.detail = "auto: case-split " + pick.name + "[" + std::to_string(pick.width) + "b] " + std::to_string(nvals) + " cubes (sequential fallback); " + r.detail;
    return r;
  };

  auto run_slice = [&](int i) {
    Lec_options o = opts;
    o.engine = "ind";
    o.work_budget = kCubeTimeout;
    o._split_name = pick.name;
    o._split_values = slices[i];
    return safe_prove_equal(ref, impl, o, sub_lib);
  };
  auto race = fork_race<Query_result>(
      nworkers, run_slice, serialize_result, deserialize_result, [](int, const Query_result& r) { return r.verdict == Verdict::Refuted; },
      race_deadline_ms(opts), 0, solver_job_units(ref, impl, 1, &opts, sub_lib));
  if (!race.forked) {
    return run_seq();
  }
  const auto& got = race.results;
  const auto& done = race.done;
  const int refuter = race.winner;
  std::string tag = pick.name + "[" + std::to_string(pick.width) + "b] " + std::to_string(nworkers) + " workers x " + std::to_string(nvals) + " cubes";
  // cvc5 accounting over EVERY cube worker that came back, not just the winner:
  // each one solved its own slice in its own process, and reporting only the
  // first-REFUTED cube's numbers would hide the whole sweep's cost. A worker
  // that was killed (or never deserialized) contributes an empty struct.
  Cvc5_stats cubes;
  long long cubes_solve_ms = 0;
  for (int i = 0; i < nworkers; ++i) {
    if (done[i]) {
      cubes += got[i].cvc5;
      cubes_solve_ms += got[i].solve_work;
    }
  }
  if (refuter >= 0) {
    Query_result out = got[refuter];
    out.engine = "casesplit";
    out.split_used = pick.name;
    out.elapsed_work = now_ms(t0);
    out.detail = "auto: case-split " + tag + " REFUTED; " + out.detail;
    out.cvc5 = cubes;  // assign: got[refuter].cvc5 is already one of the summands
    out.solve_work = cubes_solve_ms;
    return out;
  }
  int proven = 0, unknown = 0;
  for (int i = 0; i < nworkers; ++i) {
    if (done[i] && got[i].verdict == Verdict::Proven) {
      ++proven;
    } else {
      ++unknown;
    }
  }
  Query_result out;
  out.engine = "casesplit";
  out.split_used = pick.name;
  out.elapsed_work = now_ms(t0);
  out.cvc5 = cubes;
  out.solve_work = cubes_solve_ms;
  if (unknown == 0) {
    out.verdict = Verdict::Proven;
    // PREPEND onto a worker's detail rather than replacing it. Assigning here
    // discarded every cube's deserialized detail -- including any width/sign
    // reconciliation disclosure the worker emitted -- on what is the DEFAULT
    // path for a combinational miter (formal.partitions defaults to 4). The
    // REFUTED branch above already seeds from the refuting worker.
    for (size_t i = 0; i < got.size(); ++i) {
      if (done[i] && got[i].verdict == Verdict::Proven && !got[i].detail.empty()) {
        out.detail = got[i].detail;
        break;
      }
    }
    out.detail = "auto: case-split " + tag + " PROVEN (every cube UNSAT)" + (out.detail.empty() ? "" : "; " + out.detail);
  } else {
    out.verdict = Verdict::Undecided;  // undecided: caller falls back to monolithic ind
    out.detail = "auto: case-split " + tag + " undecided (" + std::to_string(proven) + " workers proven, " + std::to_string(unknown) + " not)";
    for (int i = 0; i < nworkers; ++i) {
      if (!race.death[i].empty()) {
        out.detail += "; worker " + std::to_string(i) + " died: " + race.death[i];
      }
    }
  }
  return out;
}

Query_result run_auto_portfolio(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& original, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  Lec_options opts = original;
  const auto start = livehd::work_clock::now();
  if (opts._work_end == livehd::work_clock::time_point{} && opts.work_budget > 0) {
    opts._work_end = start + std::chrono::seconds(opts.work_budget);
  }
  if (opts._bmc_reserved_work > 0) {
    auto bmc = opts;
    bmc.engine = "bmc";
    bmc.work_budget = opts._bmc_reserved_work;
    auto result = prove_equal_isolated(ref, impl, bmc, sub_lib);
    result.detail = "reserved budget goes directly to BMC; " + result.detail;
    return result;
  }
  absl::flat_hash_set<hhds::Graph*> seen;
  const bool comb = graph_is_combinational(ref, sub_lib, seen) && graph_is_combinational(impl, sub_lib, seen);
  // Strategy hint from the persistent cache (the engine that settled this
  // entity last run). ORDERING ONLY: the hinted engine's arm starts first, and
  // everything else in the portfolio still runs when it does not settle the
  // (possibly edited) design, so a hint can speed a verdict but never change it.
  const std::string hint = opts._preferred_engine == "ind" || opts._preferred_engine == "bmc" ? opts._preferred_engine : "";
  opts._preferred_engine.clear();
  auto hint_note = [&hint](Query_result& r, std::string_view engine) {
    if (!hint.empty() && engine == hint && (r.verdict == Verdict::Proven || r.verdict == Verdict::Refuted)) {
      r.detail = "auto: strategy hint tried " + hint + " first and settled; " + r.detail;
    }
  };
  struct Arm {
    std::string engine, profile;
    // "" = the run's own formal.lec.decompose. "false" = this BMC arm skips the
    // per-cut sweep and asks the one monolithic query (see the mono-arm note
    // where the sequential auto arms are built).
    std::string decompose;
    std::string label() const { return engine + ":" + profile + (decompose == "false" ? "/mono" : ""); }
  };
  std::vector<Arm> arms;
  // Work already spent before the race below (a case split that did not settle).
  Cvc5_stats carried;
  long long spent = 0;
  if (comb && opts.portfolio == "auto") {
    // A hinted ind replays the strategy that settled last time: the single ind
    // query, ahead of the case split.
    if (hint != "ind" && opts.partitions >= 2 && opts.split != "none" && !opts.split.empty()) {
      auto cs = run_case_split(ref, impl, opts, sub_lib);
      if (cs.engine == "casesplit" && (cs.verdict == Verdict::Proven || cs.verdict == Verdict::Refuted)) {
        return cs;
      }
      carried += cs.cvc5;
      spent += cs.solve_work;
    }
    if (opts.int_blast != "auto" || is_sampled(opts.effort)) {
      auto single = opts;
      single.engine = "ind";
      auto r = prove_equal_isolated(ref, impl, single, sub_lib);
      r.detail = "auto: combinational (no flop/latch/mem) -> single ind query, bmc skipped; " + r.detail;
      r.cvc5 += carried;
      r.solve_work += spent;
      hint_note(r, "ind");
      return r;
    }
    // int_blast=auto: the BV solve first, and the int-blast retry (cvc5
    // solve-bv-as-int, iand) as a DEFERRED second leg inside the same wall
    // allowance -- it starts only when BV has not settled within a slice
    // quantum. Under one parent-owned deadline a sequential retry after a BV
    // timeout would have no time left, which silently dropped the retry for
    // every combinational arithmetic miter.
    arms = {
        {"ind", opts.profile},
        {"ind",   "intblast"}
    };
  } else if (opts.portfolio == "auto") {
    // Induction leads: it is the only arm that settles an equivalent design
    // unbounded, and when admission runs fewer arms than this list (a loaded
    // host, lhd.jobs) the first arm gets the CPU first. A hinted bmc leads
    // instead. Time slicing (fork_race) still gives every arm its turn.
    arms = {
        {"ind", opts.profile},
        {"bmc", opts.profile},
        {"bmc",       "lazy"}
    };
    // The two shapes of the SAME bounded check. The per-cut sweep re-runs cvc5
    // preprocessing over the unrolling once per (output, cycle); the monolithic
    // query pays it once but leaves one large miter to the SAT search. Neither
    // proves more and neither is always faster (measured on lhdsuite picorv32,
    // bound 6: monolithic 6 s refuting / 16 s bounded-proving, sweep 35+ s /
    // over 120 s; the sweep exists for miters the search chokes on). So under
    // decompose=auto both race when lhd.jobs allows a second solver. With one
    // job the primary BMC arm is the monolithic one -- BMC only decides once
    // induction has not proven, where a real difference is likely and one
    // query finds it -- and the lazy-profile arm keeps the sweep.
    // LHD_LEC_MONO_ARM=0 keeps the sweep-only arms, for an A/B of the two.
    const char* mono_env = livehd::debug::env<"LHD_LEC_MONO_ARM">();
    if (opts.decompose == "auto" && !(mono_env != nullptr && std::string_view{mono_env} == "0")) {
      if (livehd::Job_manager::global().ceiling() >= 2) {
        arms.insert(arms.begin() + 2, Arm{"bmc", opts.profile, "false"});
      } else {
        arms[1].decompose = "false";
      }
    }
    if (hint == "bmc") {
      std::swap(arms[0], arms[1]);
    }
    if (opts.int_blast != "off") {
      arms.push_back({"bmc", "intblast"});
    }
  } else {
    size_t pos = 0;
    while (pos < opts.portfolio.size()) {
      const auto end = opts.portfolio.find(',', pos), colon = opts.portfolio.find(':', pos);
      if (colon == std::string::npos || (end != std::string::npos && colon >= end)) {
        throw std::invalid_argument("formal.portfolio expects engine:profile entries");
      }
      Arm arm{opts.portfolio.substr(pos, colon - pos), opts.portfolio.substr(colon + 1, (end == std::string::npos ? opts.portfolio.size() : end) - colon - 1)};
      if (arm.engine != "bmc" && arm.engine != "ind") {
        throw std::invalid_argument("portfolio engines are bmc or ind");
      }
      const auto& profile = solver_profile(arm.profile);
      if (profile.incremental) {
        throw std::invalid_argument("verify is not a LEC portfolio profile");
      }
      arms.push_back(std::move(arm));
      if (end == std::string::npos) {
        break;
      }
      pos = end + 1;
    }
  }
  if (arms.empty()) {
    throw std::invalid_argument("formal.portfolio must contain at least one arm");
  }
  const auto units = solver_job_units(ref, impl, opts.bound, &opts, sub_lib);
  auto run = [&](int i) {
    auto o = opts;
    o.engine = arms[i].engine;
    o.profile = arms[i].profile;
    o.partitions = 1;
    o.portfolio = "auto";
    if (!arms[i].decompose.empty()) {
      o.decompose = arms[i].decompose;
    }
    if (o.profile == "intblast") {
      o.int_blast = "iand";
      o._int_blast_auto = opts._int_blast_auto || (opts.portfolio == "auto" && opts.int_blast == "auto" && opts.profile != "intblast");
    }
    const auto t0 = livehd::work_clock::now();
    auto r = safe_prove_equal(ref, impl, o, sub_lib);
    if (o.engine == "ind") {
      r = finish_packed_base(ref, impl, o, std::move(r), sub_lib);
    }
    r.engine = o.engine;
    r.elapsed_work = now_ms(t0);
    return r;
  };
  auto trust = [&](int i, const Query_result& r) {
    return (arms[i].engine == "ind" && r.verdict == Verdict::Proven && (!r.packed_scalar_step_proven || r.packed_scalar_base_proven))
           || (arms[i].engine == "bmc" && r.verdict == Verdict::Refuted) || (comb && (r.verdict == Verdict::Proven || r.verdict == Verdict::Refuted));
  };
  // One-sided BOX compare points (bbin:/bbox:) come from the shared encoder and
  // miter, not from an engine: once one arm reports them, every arm ends
  // UNPAIRED on this miter (an incomplete correspondence decides nothing either
  // way), and the hierarchical driver answers it with a flat retry. Waiting for
  // the other arms only spent the wall allowance that retry needs --
  // matched_filter_4's collapsed top burned ~9 s of bmc arms in a debug build
  // and left its flat retry too little time to prove.
  auto bounded_winner = [&](const Race_result<Query_result>& race) {
    for (size_t i = 0; i < arms.size(); ++i) {
      if (race.done[i] && has_unmatched_box(race.results[i])) {
        return static_cast<int>(i);  // an early STOP, not a verdict (see the winner handling below)
      }
    }
    const Query_result* induction = nullptr;
    for (size_t i = 0; i < arms.size(); ++i) {
      if (arms[i].engine == "ind") {
        if (!race.done[i]) {
          return -1;
        }
        if (!induction) {
          induction = &race.results[i];
        }
      }
    }
    for (size_t i = 0; i < arms.size(); ++i) {
      Query_result bounded;
      if (arms[i].engine == "bmc" && race.done[i] && try_bounded_proven(race.results[i], bounded, induction)) {
        return static_cast<int>(i);
      }
    }
    return -1;
  };
  const long long race_ms = race_deadline_ms(opts);  // 0: no race deadline
  // The combinational int-blast leg is the BV solve's retry: a deferred method
  // (fork_race starts it only once the BV arms finished without a trusted
  // result -- never on elapsed time), so a miter BV settles never pays for a
  // second solver.
  const long long retry_after_ms = 1;
  auto race = fork_race<Query_result>(
      static_cast<int>(arms.size()), run, serialize_result, deserialize_result, trust, race_ms, 0, units,
      [&](int i) { return arms[i].engine == "ind" ? 0 : 1; }, bounded_winner,
      [&](int i) {
        uint64_t estimate = arms[i].engine == "ind" ? units / std::max(1, opts.bound) : units;
        if (arms[i].profile == "intblast") {
          estimate *= 2;
        } else if (arms[i].profile == "eager-kissat" || arms[i].profile == "eager-cms") {
          estimate = (estimate * 3 + 1) / 2;
        }
        return estimate;
      },
      [&](int i) -> long long { return comb && arms[i].profile == "intblast" ? retry_after_ms : 0; });
  if (!race.forked) {
    auto r = run_auto_sequential(ref, impl, opts, sub_lib);
    r.cvc5 += carried;
    r.solve_work += spent;
    return r;
  }
  Cvc5_stats total = carried;
  long long solve_work = spent;
  std::vector<Portfolio_arm_stats> reports;
  // An early stop on one-sided box points (see has_unmatched_box) is not a winner.
  const bool box_stop = race.winner >= 0 && has_unmatched_box(race.results[race.winner]);
  for (size_t i = 0; i < arms.size(); ++i) {
    auto& r = race.results[i];
    if (box_stop && !race.done[i]) {
      r.verdict = Verdict::Undecided;
      r.detail = "stopped: " + arms[race.winner].label() + " found one-sided box compare points, which no engine can pair on this miter";
    } else if (!race.death[i].empty()) {
      r.verdict = Verdict::Undecided;  // died without a result: say what killed it (out of memory / crash)
      r.detail = "worker died: " + race.death[i];
    }
    if (r.engine.empty()) {
      r.engine = arms[i].engine;
    }
    total += r.cvc5;
    solve_work += r.solve_work;
    reports.push_back({arms[i].engine, arms[i].profile + (arms[i].decompose == "false" ? "/mono" : ""), vname(r), race.arm_ms[i],
                       !box_stop && race.winner == static_cast<int>(i), race.started[i] && !race.done[i], race.queued[i]});
  }
  auto finish = [&](Query_result r) {
    r.cvc5 = total;
    r.solve_work = solve_work;
    r.arms = reports;
    r.elapsed_work = now_ms(start);
    return r;
  };
  if (race.winner >= 0 && !box_stop) {
    auto r = race.results[race.winner];
    if (!comb && arms[race.winner].engine == "bmc" && r.verdict == Verdict::Proven) {
      const Query_result* induction = nullptr;
      for (size_t i = 0; i < arms.size(); ++i) {
        if (arms[i].engine == "ind") {
          induction = &race.results[i];
          break;
        }
      }
      Query_result bounded;
      if (try_bounded_proven(r, bounded, induction)) {
        r = std::move(bounded);
      }
    }
    if (comb) {
      r.detail
          = "auto: combinational (no flop/latch/mem) -> single ind query, bmc skipped; "
            + (arms[race.winner].profile == "intblast" ? std::string{"int-blast retry (the BV solve did not settle within its work allowance; re-solved as "
                                                                     "unbounded integers (iand) in the same allowance): "}
                                                       : std::string{})
            + r.detail;
    } else {
      r.detail = "auto: " + arms[race.winner].label() + " reached " + vname(r) + " (the lowest-index settled arm of the raced ind|bmc profiles); " + r.detail;
    }
    hint_note(r, arms[race.winner].engine);
    return finish(std::move(r));
  }
  // A name-paired induction step is conditional. Pair it only with its matching
  // profile's reset-base evidence; never turn a step alone into a theorem.
  for (size_t i = 0; i < arms.size(); ++i) {
    if (arms[i].engine == "ind") {
      for (size_t j = 0; j < arms.size(); ++j) {
        if (arms[j].engine == "bmc" && arms[j].profile == arms[i].profile) {
          Query_result proven;
          if (try_packed_scalar_proven(race.results[i], race.results[j], proven)) {
            return finish(std::move(proven));
          }
        }
      }
    }
  }
  const Query_result* induction = nullptr;
  for (size_t i = 0; i < arms.size(); ++i) {
    if (arms[i].engine == "ind" && !induction) {
      induction = &race.results[i];
    }
  }
  for (size_t i = 0; i < arms.size(); ++i) {
    if (arms[i].engine == "bmc") {
      Query_result bounded;
      if (try_bounded_proven(race.results[i], bounded, induction)) {
        return finish(std::move(bounded));
      }
    }
  }
  // Every arm undecided. Fold them (owner ruling 2026-10-14): the shared
  // encoder/miter flags, the correspondence lists and any witness survive, and
  // the deciding arm's own cause classifies the outcome (cause_detail) instead
  // of whichever keyword wins a substring race over the concatenation.
  Query_result undecided;
  undecided.verdict = Verdict::Undecided;
  undecided.engine = "auto";
  undecided.detail = "auto: every engine/profile arm was undecided";
  undecided.nothing_compared = !arms.empty();
  std::vector<const Query_result*> legs;
  for (size_t i = 0; i < arms.size(); ++i) {
    const auto& r = race.results[i];
    legs.push_back(&r);
    undecided.detail += "; " + arms[i].label() + "=" + vname(r) + ": " + r.detail;
    // One encoder and one miter serve every arm: a refusal in any arm is a
    // design-level refusal, and the miter is empty only if every arm saw it so.
    undecided.unsupported = undecided.unsupported || r.unsupported;
    undecided.nothing_compared = undecided.nothing_compared && r.nothing_compared;
    undecided.budget_killed = undecided.budget_killed || r.budget_killed;
    undecided.ind_budget_killed = undecided.ind_budget_killed || (arms[i].engine == "ind" && (r.budget_killed || r.ind_budget_killed));
    if (undecided.unmatched_ref.empty() && undecided.unmatched_impl.empty()) {
      undecided.unmatched_ref = r.unmatched_ref;
      undecided.unmatched_impl = r.unmatched_impl;
    }
    if (arms[i].engine == "bmc" && undecided.witness.empty() && !r.witness.empty()) {
      undecided.witness = r.witness;  // a bmc divergence over the matched portion (incomplete correspondence)
      undecided.trace = r.trace;
    }
    if (arms[i].engine == "ind" && undecided.step_cex.empty() && !r.witness.empty()) {
      undecided.step_cex = r.witness;  // an induction-step lead, never a counterexample
    }
  }
  if (const int k = deciding_attempt(legs); k >= 0) {
    const auto& leg = *legs[static_cast<size_t>(k)];
    undecided.cause_detail = "auto: " + arms[static_cast<size_t>(k)].label() + ": " + (leg.cause_detail.empty() ? leg.detail : leg.cause_detail);
  }
  if (comb) {
    undecided.detail = "auto: combinational (no flop/latch/mem) -> single ind query, bmc skipped; " + undecided.detail;
    // The ind hint went ahead of the case split; it did not settle, so the
    // portfolio continues with the split it skipped (hints are ordering only).
    if (hint == "ind" && opts.partitions >= 2 && opts.split != "none" && !opts.split.empty()
        && (opts._work_end == livehd::work_clock::time_point{} || livehd::work_clock::now() < opts._work_end)) {
      auto cs = run_case_split(ref, impl, opts, sub_lib);
      if (cs.engine == "casesplit" && (cs.verdict == Verdict::Proven || cs.verdict == Verdict::Refuted)) {
        cs.cvc5 += total;
        cs.solve_work += solve_work;
        cs.arms = reports;
        return cs;
      }
      total += cs.cvc5;
      solve_work += cs.solve_work;
    }
  }
  return finish(std::move(undecided));
}

template <class Solver>
bool assert_monitor_assumptions(cvc5::TermManager& tm, Solver& solver, Encoder& enc, const std::vector<Monitor>* monitors, const Io_name_map<Val>& inputs,
                                const Io_name_map<Val>& state, const Encoded& impl, std::string_view prefix, std::string& error) {
  for (size_t mi = 0; monitors != nullptr && mi < monitors->size(); ++mi) {
    const Monitor& mon = (*monitors)[mi];
    if (mon.graph == nullptr) {
      continue;
    }
    Io_name_map<Val> msh;
    for (const auto& b : mon.binds) {
      const Val* v = nullptr;
      if (b.src == Monitor::Bind::Src::input) {
        if (auto it = inputs.find(b.key); it != inputs.end()) {
          v = &it->second;
        }
      } else if (b.src == Monitor::Bind::Src::output) {
        if (auto it = impl.outputs.find(b.key); it != impl.outputs.end()) {
          v = &it->second;
        }
      } else if (auto it = state.find(b.key); it != state.end()) {
        v = &it->second;
      }
      if (v == nullptr) {
        error = "formal helper '" + mon.block + "' binding '" + b.ident + "' <- '" + b.key + "' did not resolve";
        return false;
      }
      msh[b.ident] = *v;
    }
    enc.set_emit_props(true);
    Encoded me = enc.encode(mon.graph, &msh, std::string(prefix) + "h" + std::to_string(mi) + "_", nullptr, nullptr);
    if (!me.ok) {
      error = "formal helper '" + mon.block + "' encode failed: " + me.error;
      return false;
    }
    for (const auto& [l, r] : me.equalities) {
      solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
    }
    int nprops = 0;
    for (const auto& [name, cond] : me.outputs) {
      constexpr std::string_view pfx{"\x04prop:", 6};
      if (name.substr(0, pfx.size()) != pfx) {
        continue;
      }
      std::string_view rest{name.data() + pfx.size(), name.size() - pfx.size()};
      auto first = rest.find('\x1f');
      auto second = first == std::string_view::npos ? std::string_view::npos : rest.find('\x1f', first + 1);
      std::string_view kind = first == std::string_view::npos
                                  ? std::string_view{}
                                  : rest.substr(first + 1, second == std::string_view::npos ? std::string_view::npos : second - first - 1);
      if (kind != "assume") {
        error = "formal helper '" + mon.block + "' was not normalized to an assume";
        return false;
      }
      const int w = cond.width > 0 ? cond.width : 1;
      solver.assertFormula(tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, cond, w), tm.mkBitVector(static_cast<uint32_t>(w), 0)}));
      ++nprops;
    }
    if (nprops == 0) {
      error = "formal helper '" + mon.block + "' contains no encodable assumption";
      return false;
    }
  }
  return true;
}

// "\x04prop:<occ>\x1f<kind>\x1f<loc>\x1f<msg>" (encoder set_emit_props contract;
// msg is last so it may contain anything).
struct Prop_key {
  int occ = -1;
  std::string kind{"assert"};
  std::string loc, msg;
};
std::optional<Prop_key> parse_prop_key(std::string_view name) {
  constexpr std::string_view pfx{"\x04prop:", 6};
  if (name.substr(0, pfx.size()) != pfx) {
    return std::nullopt;
  }
  Prop_key k;
  std::string_view rest = name.substr(pfx.size());
  auto take = [&rest]() -> std::string_view {
    auto p = rest.find('\x1f');
    auto f = rest.substr(0, p);
    rest = p == std::string_view::npos ? std::string_view{} : rest.substr(p + 1);
    return f;
  };
  auto occ_s = take();
  k.occ = 0;
  for (char c : occ_s) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    k.occ = k.occ * 10 + (c - '0');
  }
  if (auto f = take(); !f.empty()) {
    k.kind = std::string(f);
  }
  k.loc = std::string(take());
  k.msg = std::string(rest);  // remainder: the user message, verbatim
  return k;
}

// Assert the design-authored assumes that pass.formal accepted as ACTIVE
// hypotheses (Encoded::prop_active_assume): an explicit assume_nocheck, a
// proven assume, or any assume when formal.assume_check=false. A checked
// assume pass.formal did not prove is left as a runtime check — never a
// hypothesis here.
template <class Solver>
bool assert_design_assumptions(cvc5::TermManager& tm, Solver& solver, const Encoded& encoded) {
  for (const auto& [name, cond] : encoded.outputs) {
    auto k = parse_prop_key(name);
    if (!k || !is_assume_kind(k->kind)) {
      continue;
    }
    // Assert ONLY the assumes the encoder marked active (see the rule at
    // encode.cpp: `assume_nocheck` by spelling, a plain `assume` only once
    // pass.formal proved it). The spelling of a CHECKED assume does not say that:
    // one that was never discharged (a `lg:` library loaded straight into `lhd
    // lec`, or a side compiled at O0 where pass.formal does not run) reads
    // identically, and asserting it would silently restrict the compared input
    // space — two designs that differ everywhere the assume is false would come
    // back PROVEN.
    // The final contradiction checkSat catches only a fully UNSAT hypothesis
    // set, never a merely over-restrictive one.
    if (!encoded.prop_active_assume.contains(k->occ)) {
      continue;
    }
    const int w = cond.width > 0 ? cond.width : 1;
    solver.assertFormula(tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, cond, w), tm.mkBitVector(static_cast<uint32_t>(w), 0)}));
  }
  return true;
}

// ── Tuple-leaf <-> flat-bus port bundles ────────────────────────────────────
// A Pyrope tuple-typed port compiles to PER-LEAF graph ports named
// `base.field` (any nesting depth: `req.hdr.a`), while the same design read
// from SystemVerilog carries ONE flat packed port `base` whose width is the
// SUM of the leaf widths. Name-keyed IO pairing then treats the two sets as
// unrelated free symbols — a false REFUTED when the remaining outputs still
// name-match, Unknown otherwise. `detect_port_bundles` finds the shape
// divergence from the two designs' io decl lists (declaration order, which
// GraphIO::get_input_pin_decls documents as deterministic); prove_equal
// bridges it: input leaves bind to extracts of ONE shared flat symbol, output
// bundles compare concat(leaves) == flat bus. Layout convention: the FIRST
// leaf in decl order is the MOST SIGNIFICANT bits of the flat bus (the
// SystemVerilog packed-struct layout — the first-declared field is the MSB
// range), i.e. leaf i covers bits [W - cum_i - w_i, W - cum_i - 1] where
// cum_i sums the widths of leaves 0..i-1.
struct Port_bundle {
  std::string base;                                 // flat-side port name == leaf-side "base." prefix
  bool flat_in_ref = false;                         // which side declares the FLAT bus (the other holds the leaves)
  bool is_input = false;                            // decl direction (a base never mixes directions — see the decline rules)
  int width = 0;                                    // flat width W == sum of the leaf widths
  bool flat_signed = false;                         // flat decl's sign (informational; the encoder adopts local signs)
  std::vector<std::pair<std::string, int>> leaves;  // (name, width) in decl order; FIRST = MSB
};

struct Io_decl_view {
  std::string name;
  int width = 0;  // literal declared width; 0 = unknown
  bool sgn = false;
};

std::vector<Io_decl_view> io_decl_views(hhds::Graph* g, bool inputs) {
  std::vector<Io_decl_view> v;
  auto gio = g->get_io();
  const auto& decls = inputs ? gio->get_input_pin_decls() : gio->get_output_pin_decls();
  v.reserve(decls.size());
  for (const auto& d : decls) {
    auto pin = inputs ? g->get_input_pin(d.name) : g->get_output_pin(d.name);
    v.push_back({d.name, gu::real_width(pin, *gio, d.name), !gio->is_unsign(d.name)});
  }
  return v;
}

// One direction, one orientation: fd/fo = the flat side's this-direction /
// other-direction decls, ld/lo = the leaf side's. DECLINES (silently keeps
// today's by-name pairing) on: a width-less port, `base` declared on the leaf
// side too (identical sets already pair by name — leave untouched), dotted
// `base.` leaves on the FLAT side (both sides have leaves, or a leaf coexists
// with the flat bus), an input/output direction mix under one base, or a
// width-sum mismatch. Every declined case falls back to the one-sided
// unmatched bookkeeping, which gates the verdict to Unknown — never a false
// verdict.
void match_bundles_oriented(const std::vector<Io_decl_view>& fd, const std::vector<Io_decl_view>& fo, const std::vector<Io_decl_view>& ld,
                            const std::vector<Io_decl_view>& lo, bool flat_in_ref, bool is_input, std::vector<Port_bundle>& out) {
  absl::flat_hash_set<std::string> leaf_side_names;  // every decl on the leaf side, both directions
  for (const auto& d : ld) {
    leaf_side_names.insert(d.name);
  }
  for (const auto& d : lo) {
    leaf_side_names.insert(d.name);
  }
  auto any_prefixed = [](const std::vector<Io_decl_view>& v, const std::string& p) {
    for (const auto& d : v) {
      if (d.name.size() > p.size() && d.name.compare(0, p.size(), p) == 0) {
        return true;
      }
    }
    return false;
  };
  for (const auto& f : fd) {
    if (f.width <= 0) {
      continue;  // width-less flat port: nothing sound to slice
    }
    if (leaf_side_names.count(f.name) > 0) {
      continue;  // `base` exists on both sides -> plain by-name pairing owns it
    }
    const std::string prefix = f.name + ".";
    if (any_prefixed(fd, prefix) || any_prefixed(fo, prefix)) {
      continue;  // dotted leaves on the flat side too (or leaf/flat coexistence)
    }
    if (any_prefixed(lo, prefix)) {
      continue;  // direction mix: some `base.` decls are inputs, some outputs
    }
    Port_bundle b;
    b.base = f.name;
    b.flat_in_ref = flat_in_ref;
    b.is_input = is_input;
    b.width = f.width;
    b.flat_signed = f.sgn;
    long long sum = 0;
    bool ok = true;
    for (const auto& l : ld) {
      if (l.name.size() <= prefix.size() || l.name.compare(0, prefix.size(), prefix) != 0) {
        continue;
      }
      if (l.width <= 0) {
        ok = false;  // a width-less leaf: the layout cannot be established
        break;
      }
      b.leaves.emplace_back(l.name, l.width);
      sum += l.width;
    }
    if (!ok || b.leaves.empty() || sum != f.width) {
      continue;  // width-sum mismatch (or no leaves): keep today's behavior
    }
    out.push_back(std::move(b));
  }
}

std::vector<Port_bundle> detect_port_bundles(hhds::Graph* ref, hhds::Graph* impl) {
  std::vector<Port_bundle> out;
  if (ref == nullptr || impl == nullptr) {
    return out;
  }
  const auto r_in = io_decl_views(ref, true);
  const auto r_out = io_decl_views(ref, false);
  const auto i_in = io_decl_views(impl, true);
  const auto i_out = io_decl_views(impl, false);
  match_bundles_oriented(r_in, r_out, i_in, i_out, /*flat_in_ref=*/true, /*is_input=*/true, out);    // ref flat in
  match_bundles_oriented(i_in, i_out, r_in, r_out, /*flat_in_ref=*/false, /*is_input=*/true, out);   // impl flat in
  match_bundles_oriented(r_out, r_in, i_out, i_in, /*flat_in_ref=*/true, /*is_input=*/false, out);   // ref flat out
  match_bundles_oriented(i_out, i_in, r_out, r_in, /*flat_in_ref=*/false, /*is_input=*/false, out);  // impl flat out
  return out;
}

// Whether a register, latch or memory of `g` takes a value that one of the top inputs `resets` has a part in, by any pin: a
// synchronous reset may have no reset pin (`if (rst) m <= 16'h5678` is a whole-array write). A box passes it on.
bool reset_reaches_state(hhds::Graph* g, const Io_name_map<bool>& resets, const auto* collapsed) {
  absl::flat_hash_set<std::string> reached;  // combinational nodes
  const auto reads_reset = [&](const hhds::Occurrence_node& node) {
    for (auto sink : node.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        if (drv.is_const()) {
          continue;
        }
        if (graph_util::is_graph_input_pin(drv) ? drv.get_graph() == g && resets.contains(std::string(graph_util::pin_name_of(drv)))
                                                : reached.contains(std::string(drv.get_master_node().get_hier_name()))) {
          return true;
        }
      }
    }
    return false;
  };
  const auto is_state = [](const hhds::Occurrence_node& node) {
    const auto op = graph_util::type_op_of(node);
    return op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Memory;
  };
  for (size_t before = 1; before != reached.size();) {
    before = reached.size();
    for (auto node : g->occurrences(collapsed).nodes(hhds::Node_order::forward)) {
      if (!is_state(node) && reads_reset(node)) {
        reached.emplace(node.get_hier_name());
      }
    }
  }
  for (auto node : g->occurrences(collapsed).nodes(hhds::Node_order::forward)) {
    if (is_state(node) && reads_reset(node)) {
      return true;
    }
  }
  return false;
}

// Longest flop-weighted path from a primary input/constant to any node. State
// nodes are loop breakers in HHDS and are deliberately yielded before the
// combinational body, so a single occurrences().nodes(hhds::Node_order::forward) sweep cannot accumulate a
// chain such as p0 -> p1 -> out: its state-node order is not a next-state
// dependency order. Use an explicit DFS stack (the old recursive definition,
// without its large-design stack overflow) and cut feedback back-edges at an
// active node. Parallel paths take MAX; serial flops add their pipeline depth.
int pipeline_flush_latency(hhds::Graph* g) {
  struct Frame {
    hhds::Occurrence_node node;
    std::string id;
    std::vector<hhds::Occurrence_node> deps;
    size_t next = 0;
    int base = 0;
  };

  absl::flat_hash_map<std::string, int> memo;
  absl::flat_hash_set<std::string> active;

  auto depth_of = [](const hhds::Occurrence_node& node) {
    if (graph_util::type_op_of(node) != Ntype_op::Flop) {
      return 0;
    }
    auto pm = graph_util::get_driver_of_sink_name(node, "pipe_min");
    if (pm.is_const()) {
      int d = static_cast<int>(graph_util::const_of(pm).to_just_i64());
      if (d > 1) {
        return d;
      }
    }
    return 1;
  };
  auto make_frame = [](const hhds::Occurrence_node& node) {
    Frame frame{node, std::string(node.get_hier_name()), {}};
    // Occurrence_node::inp_sorted_pins() is the hier-resolving pin walk, and
    // both halves are load-bearing: SORTED yields the node-as-pin (port 0)
    // first and then ascending port order (raw inp_pins() omits port 0, where a
    // banked cell's first operand lives), and the PLURAL get_driver_pins()
    // keeps BOTH drivers of a compact-loop carry-in. One dep per DRIVER is the
    // faithful count -- a two-driver sink used to contribute two in-edges here.
    for (auto sink : node.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        if (graph_util::is_graph_input_pin(drv) || drv.is_const()) {
          continue;  // skips this DRIVER, which is what skipping its edge did
        }
        frame.deps.push_back(drv.get_master_node());
      }
    }
    return frame;
  };
  auto evaluate = [&](const hhds::Occurrence_node& root) {
    const std::string root_id{root.get_hier_name()};
    if (auto it = memo.find(root_id); it != memo.end()) {
      return it->second;
    }

    std::vector<Frame> stack;
    stack.push_back(make_frame(root));
    active.insert(root_id);
    while (!stack.empty()) {
      if (stack.back().next < stack.back().deps.size()) {
        auto dep = stack.back().deps[stack.back().next++];
        auto id = std::string(dep.get_hier_name());
        if (auto it = memo.find(id); it != memo.end()) {
          stack.back().base = std::max(stack.back().base, it->second);
        } else if (!active.contains(id)) {
          active.insert(id);
          stack.push_back(make_frame(dep));
        }
        continue;
      }

      int total = stack.back().base + depth_of(stack.back().node);
      std::string id = std::move(stack.back().id);
      memo[id] = total;
      active.erase(id);
      stack.pop_back();
      if (!stack.empty()) {
        stack.back().base = std::max(stack.back().base, total);
      }
    }
    return memo.at(root_id);
  };

  int result = 0;
  for (auto node : g->occurrences().nodes(hhds::Node_order::forward)) {
    result = std::max(result, evaluate(node));
  }
  return result;
}

// ---------------------------------------------------------------------------
// Top-level primary-input carrier, shared by both designs and by BOTH engines
// (BMC's collect_ins and the inductive scan_inputs).
//
// A port is a BIT VECTOR. When both sides declare it at the SAME width it is one
// bus: the free symbol is the whole port, and each side reads those bits with
// its OWN declared sign (Encoder::encode adopts the local sign), so `input
// signed [3:0] b` sign-extends where `input [3:0] b` zero-extends, exactly as
// the two modules do on the same four wires. Restricting such a pair to the
// values both signs agree on would hide every sign-vs-zero-extension bug
// (b = 4'b1xxx is where they differ).
//
// RULE for a WIDTH disagreement: it is reconciled by ENLARGING the smaller view
// to match the larger, never by refusing and never by truncating. The narrower
// declaration is the bus both modules are driven from, and it reaches the wider
// port the way a Verilog port connection does: extended by ITS OWN sign.
//
//   u8 vs u4  -> a free u4, zero-extended to 8 bits   (u8 side sees [0,15])
//   u3 vs s5  -> a free u3, zero-extended to 5 bits   (s5 side sees [0,7])
//   s4 vs s8  -> a free s4, sign-extended to 8 bits   (s8 side sees [-8,7])
//   s3 vs u8  -> a free s3, sign-extended to 8 bits   (u8 side sees 0..3 and
//                252..255, the s3 side -4..3 on the same low bits)
//
// Two facts fall out of that, and they are different widths:
//
//   `w`      -- the CARRIER, the widest declaration, so no side is ever
//               truncated. `sgn` records whether either side is signed.
//   `min_w`  -- the FREE SYMBOL, the narrowest declaration, extended up to
//               `w` by that declaration's sign (`narrow_unsign`).
//
// Freeing the symbol at the carrier width instead lets the solver pick a value
// the narrower port cannot hold, and the two designs then read the same bits
// differently -- a FALSE REFUTED with an unreachable witness (`input signed
// [1:0] a` vs `input a` refuted at a=2, which a 1-bit port cannot produce).
// Restricting it to the VALUES both domains share is the opposite mistake: for
// a signed narrow port facing a wider unsigned one that drops the narrow port's
// whole negative half, exactly where sign and zero extension differ, and a
// sign-vs-zero-extension bug reports PROVEN.
//
// Reconciliation is an ASSUMPTION: a port the impl narrowed by mistake is
// spelled exactly like one the two front ends merely declare differently, so a
// real dropped-bit bug on the wider side's extra values reports PROVEN. The
// verdict DISCLOSES every port it fired on.
//
// The constraint lives in the TERM, never in an assertFormula: cone_digest()
// hashes only the term, so a solver-level assumption would be invisible to the
// abc cone cache and a cached PROVEN could later be replayed without it.
struct Top_in {
  int w = 0;                  // carrier: the widest declaration
  int min_w = 0;              // the narrowest declaration: the free symbol
  bool narrow_unsign = true;  // how the narrowest declaration extends up to the carrier
  bool sgn = false;           // carrier read as signed (either side signed)
  bool seen = false;          // at least one decl merged in
  // The declared value range of a port whose width is the free symbol's (attrs::
  // declared_port_range); both sides' ranges apply when both declare one.
  std::optional<std::pair<int64_t, int64_t>> range = {};

  [[nodiscard]] int core_w() const { return min_w; }
  [[nodiscard]] bool core_unsign() const { return narrow_unsign; }

  // True once the decls disagreed in WIDTH, i.e. the shared symbol is narrower
  // than the carrier and the reconciliation is load-bearing.
  [[nodiscard]] bool reconciled() const { return core_w() > 0 && core_w() < w; }
};

// Fold one design's declaration into the shared view. Equal widths are one bus
// (core_w() == w, no extension), so only a strictly narrower declaration
// replaces the free symbol's width and sign.
inline void merge_top_in(Top_in& slot, int w, bool sgn, std::optional<std::pair<int64_t, int64_t>> range) {
  if (!slot.seen) {
    slot = Top_in{w, w, !sgn, sgn, true, range};
    return;
  }
  slot.w = std::max(slot.w, w);
  slot.sgn = slot.sgn || sgn;
  if (w < slot.min_w) {
    slot.min_w = w;
    slot.narrow_unsign = !sgn;
    slot.range = range;
  } else if (w == slot.min_w && range) {
    // A same-width port of the other sign reads a negative value's pattern differently.
    const bool same_values = !sgn == slot.narrow_unsign || (range->first >= 0 && (!slot.range || slot.range->first >= 0));
    if (!same_values) {
      return;
    }
    if (!slot.range) {
      slot.range = range;
    } else if (const auto lo = std::max(slot.range->first, range->first), hi = std::min(slot.range->second, range->second); lo <= hi) {
      slot.range = std::pair{lo, hi};
    }
  }
}

// The verdict names the ports whose declared range it relies on.
[[nodiscard]] inline std::string declared_range_disclosure(absl::flat_hash_map<std::string, std::pair<int64_t, int64_t>> ports) {
  std::vector<std::string> names;
  names.reserve(ports.size());
  for (const auto& [name, range] : ports) {
    names.push_back(std::format("{} in [{},{}]", name, range.first, range.second));
  }
  std::sort(names.begin(), names.end());
  std::string text = "; input(s) hold their declared range: ";
  for (size_t i = 0; i < names.size(); ++i) {
    text += (i != 0 ? ", " : "") + names[i];
  }
  return text;
}

// The shared symbol: a free core, enlarged to the carrier. Equal-width
// declarations give core_w() == w and this is an ordinary symbol.
[[nodiscard]] inline cvc5::Term mint_top_in(cvc5::TermManager& tm, const Top_in& in, const std::string& name) {
  const int core = std::max(1, in.core_w());
  cvc5::Term t = hold_declared_range(tm, tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(core)), name), core, in.range);
  if (core >= in.w) {
    return t;
  }
  const auto kind = in.core_unsign() ? cvc5::Kind::BITVECTOR_ZERO_EXTEND : cvc5::Kind::BITVECTOR_SIGN_EXTEND;
  return tm.mkTerm(tm.mkOp(kind, {static_cast<uint32_t>(in.w - core)}), {t});
}

// The all-ones level of a port, at its REAL width. For a reconciled port that
// is all-ones of the CORE, enlarged -- NOT all-ones of the carrier, which the
// enlarged symbol can never equal (an unsatisfiable assumption makes the whole
// solve vacuously unsat, i.e. a silent PROVEN).
[[nodiscard]] inline cvc5::Term top_in_ones(cvc5::TermManager& tm, const Top_in& in) {
  const int core = std::max(1, in.core_w());
  cvc5::Term ones = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(core), 0)});
  if (core >= in.w) {
    return ones;
  }
  const auto kind = in.core_unsign() ? cvc5::Kind::BITVECTOR_ZERO_EXTEND : cvc5::Kind::BITVECTOR_SIGN_EXTEND;
  return tm.mkTerm(tm.mkOp(kind, {static_cast<uint32_t>(in.w - core)}), {ones});
}

// ── pass.abc memory=true storage-flop bank of a Memory ─────────────────────
// pass/synth/memory_module.cpp bit-blasts a Memory `<mem>` (size x bits) into
// one bits-wide storage flop per entry named `<mem>._mem[i]` (canonical key
// `<mem>__mem[i]`), and the DFF-cell read-back (region_writer.cpp
// map_dff_cell) then splits each into one-bit library cells `<mem>._mem[i][b]`
// (b = 0..bits-1, LSB first) -- the bus-expansion standard, core/bus_name.hpp.
// The mapped design thus carries EITHER shape per entry -- the whole flop when the register stayed
// native (a Liberty without a DFF cell, pass.abc.register=false), the bit cells
// otherwise -- while the source design carries the Memory. Both LEC engines
// need that correspondence: without it the entry cuts and the Memory's array
// are unrelated free symbols, and a read of a never-written entry (a resetless
// register file right after reset: br_ram_flops_tile 16x32, EnableReset=0)
// refutes at the first checked step on a difference the hardware cannot show.
//
// Resolve, for one Memory whose canonical name is `mem_name`, the flop-side key
// of every storage cut. Name-directed and TOTAL: every entry 0..size-1 must be
// covered at the exact width, so a bank that merely shares the prefix, an entry
// mapped at another width, or a cut that also exists on the memory side (then
// it is a matched cut in its own right) yields no bank at all -- the caller
// then falls back to today's independent symbols, never to a partial tie.
// The emitted-Verilog path adds cgen's reversible memory instance encoding,
// a generated region wrapper, and sometimes a single anonymous model flop.
// Recover a candidate key while retaining the actual key for solver lookups.
// Ambiguous aliases are rejected by find_mem_entry_bank below.
std::string memory_bank_correspondence_name(std::string_view name, bool strip_region = true) {
  const auto key = canon_flop_name(name);
  const auto marker = key.find(livehd::bus_name::memory_instance_marker);
  const auto entry = key.find("_e__mem", marker);
  if (marker == std::string::npos || entry == std::string::npos) {
    return livehd::state_match::memory_bank_name(key, '_');
  }
  const auto decoded = decode_cgen_memory_correspondence(key.substr(0, entry + 2) + "_data");
  if (!decoded) {
    return key;
  }
  auto prefix = key.substr(0, marker);
  // cgen names a partition instance u_<definition>__c<color>. It is not
  // source hierarchy; a real parent before that component must still survive.
  const auto region = prefix.rfind("__c");
  auto digits = [](std::string_view text) { return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; }); };
  if (strip_region && region != std::string::npos && prefix.ends_with('_') && digits(std::string_view(prefix).substr(region + 3, prefix.size() - region - 4))) {
    auto start = prefix.rfind("_u_", region);
    if (start != std::string::npos) {
      prefix.resize(start + 1);
    } else if (prefix.starts_with("u_")) {
      prefix.clear();
    }
  }
  return livehd::state_match::memory_bank_name(prefix + decoded->substr(marker) + key.substr(entry + 2), '_');
}

// select(arr, i) for a CONSTANT index i, with read-over-write applied while it is built: a store at another
// constant index is skipped, one at i is the value, one at a symbolic index becomes an ite, and an ite of arrays
// selects through both arms. A memory paired with a flop bank is a store chain over EVERY entry, and the plain
// SELECT left each cell's obligation carrying the whole bank (quadratic: a 512x32 bank did not prove in 600 s).
static cvc5::Term select_const_index(cvc5::TermManager& tm, const cvc5::Term& arr, const cvc5::Term& idx, std::unordered_map<cvc5::Term, cvc5::Term>& memo) {
  if (auto it = memo.find(arr); it != memo.end()) {
    return it->second;
  }
  cvc5::Term out;
  if (arr.getKind() == cvc5::Kind::STORE) {
    const auto j = arr[1];
    if (j.getKind() == cvc5::Kind::CONST_BITVECTOR && idx.getKind() == cvc5::Kind::CONST_BITVECTOR) {
      out = j == idx ? arr[2] : select_const_index(tm, arr[0], idx, memo);
    } else {
      // Under `j == idx` the stored value of a masked write reads the array it writes at j (read-modify-write:
      // (old & ~mask) | (data & mask), old = select(arr[0], j)). There j IS idx, so that read is the entry below,
      // already being built: one substitution, not a mux over every entry per stored bit.
      const auto rest = select_const_index(tm, arr[0], idx, memo);
      cvc5::Term value = arr[2];
      if (idx.getKind() == cvc5::Kind::CONST_BITVECTOR) {
        value = value.substitute({tm.mkTerm(cvc5::Kind::SELECT, {arr[0], j}), j}, {rest, idx});
      }
      out = tm.mkTerm(cvc5::Kind::ITE, {tm.mkTerm(cvc5::Kind::EQUAL, {j, idx}), value, rest});
    }
  } else if (arr.getKind() == cvc5::Kind::ITE) {
    out = tm.mkTerm(cvc5::Kind::ITE, {arr[0], select_const_index(tm, arr[1], idx, memo), select_const_index(tm, arr[2], idx, memo)});
  } else {
    out = tm.mkTerm(cvc5::Kind::SELECT, {arr, idx});
  }
  memo.emplace(arr, out);
  return out;
}
static cvc5::Term select_const_index(cvc5::TermManager& tm, const cvc5::Term& arr, const cvc5::Term& idx) {
  std::unordered_map<cvc5::Term, cvc5::Term> memo;
  return select_const_index(tm, arr, idx, memo);
}

using Mem_entry_bank = livehd::state_match::Memory_bank;
struct Mem_bank_index {
  Io_name_map<std::pair<std::string, int>> candidates;
  absl::flat_hash_set<std::string> matched;
  Mem_bank_index(const Io_name_map<int>& bank_flops, const Io_name_map<int>& mem_side_flops,
                 const std::vector<livehd::state_match::Memory_projection>& projections, bool memory_in_impl) {
    // Build once per side, rather than rescanning every flop for every memory.
    // Several actual states with the same alias cannot direct a total tie.
    for (const auto& [key, width] : bank_flops) {
      // Preserve the complete hierarchy when both sides passed through the
      // same partition wrapper. Also index the region-free alias for a raw
      // Memory compared with a newly partitioned/mapped implementation.
      for (bool strip_region : {false, true}) {
        auto alias = memory_bank_correspondence_name(key, strip_region);
        auto [it, fresh] = candidates.emplace(alias, std::pair{key, width});
        if (!fresh && it->second.first != key) {
          it->second.second = -1;  // two actual states: no unique correspondence
        }
      }
    }
    // Replay semdiff's shared matcher result only when every actual storage
    // key, width and canonical name still agrees with the current encoding.
    for (const auto& projection : projections) {
      if (projection.memory_in_impl != memory_in_impl) {
        continue;
      }
      if (projection.entries <= 0 || projection.bits <= 0 || projection.bank.entry_keys.size() != static_cast<size_t>(projection.entries)
          || projection.bank.bit_keys.size() != static_cast<size_t>(projection.entries)) {
        continue;
      }
      const auto base = memory_correspondence_name(projection.memory_key);
      std::vector<std::pair<std::string, std::pair<std::string, int>>> replay;
      std::set<std::string> used;
      bool valid = true;
      const auto check = [&](const std::string& name, const std::string& raw_key, int width) {
        const auto key = canon_flop_name(raw_key);
        const auto it = bank_flops.find(key);
        if (it == bank_flops.end() || it->second != width || !used.insert(key).second
            || (memory_bank_correspondence_name(key, false) != name && memory_bank_correspondence_name(key, true) != name)) {
          return false;
        }
        replay.push_back({
            name, {key, width}
        });
        return true;
      };
      for (int i = 0; i < projection.entries && valid; ++i) {
        const auto entry = livehd::bus_name::entry(base + "__mem", i);
        if (!projection.bank.entry_keys[i].empty()) {
          valid = check(entry, projection.bank.entry_keys[i], projection.bits);
        } else {
          valid = projection.bank.bit_keys[i].size() == static_cast<size_t>(projection.bits);
          for (int b = 0; b < projection.bits && valid; ++b) {
            valid = check(livehd::bus_name::bit(entry, b), projection.bank.bit_keys[i][b], 1);
          }
        }
      }
      if (valid) {
        for (const auto& [name, candidate] : replay) {
          auto [it, fresh] = candidates.emplace(name, candidate);
          if (!fresh && it->second.first != candidate.first) {
            it->second.second = -1;
          }
        }
      }
    }
    for (const auto& [key, width] : mem_side_flops) {
      (void)width;
      matched.insert(memory_bank_correspondence_name(key, false));
      matched.insert(memory_bank_correspondence_name(key, true));
    }
  }
};
std::optional<Mem_entry_bank> find_mem_entry_bank(const std::string& mem_name, const Mem_sig& sig, const Mem_bank_index& index) {
  return livehd::state_match::memory_bank(memory_correspondence_name(mem_name), sig.size, sig.bits, index.candidates, index.matched, '_');
}

struct Packed_scalar_bridge {
  std::string wide_key;
  std::vector<std::string> bit_keys;  // LSB first
  // A mapped region's partition wrapper prefix is representation-only: once
  // the LEC hierarchy driver inlines that one-sided wrapper, the embedded
  // source register name is exact. Other suffix matches remain speculative and
  // require a reachable base.
  bool structural_partition = false;
  std::vector<int> widths;  // empty for one-bit cells; otherwise one width per field
  int width_at(size_t i) const { return widths.empty() ? 1 : widths[i]; }
  int total_width() const {
    int sum = 0;
    for (size_t i = 0; i < bit_keys.size(); ++i) {
      sum += width_at(i);
    }
    return sum;
  }
};

// Legacy spelling only. pass.partition now leaves its region wrappers
// anonymous: inline/flatten give them an empty prefix and cgen emits them as
// `__flat___<module>`, which logical_hier_name already treats as transparent.
// The `sub_<digits>` match remains for netlists emitted before that naming.
bool is_synthetic_partition_prefix(std::string_view prefix) {
  constexpr std::string_view marker = "sub_";
  if (!prefix.starts_with(marker) || prefix.size() == marker.size()) {
    return false;
  }
  return std::all_of(prefix.begin() + static_cast<std::ptrdiff_t>(marker.size()), prefix.end(), [](unsigned char c) { return std::isdigit(c); });
}

// Parse the stable loop-replica spelling produced by uPass, e.g.
// `tree_valid__li64_valid_r`. The numeric occurrence is deliberately removed
// from the group key; its value supplies the bit/stage order.
bool split_loop_replica_key(std::string_view key, std::string& group, int& replica) {
  const auto mark = key.rfind("__li");
  if (mark == std::string_view::npos) {
    return false;
  }
  size_t end = mark + 4;
  while (end < key.size() && std::isdigit(static_cast<unsigned char>(key[end]))) {
    ++end;
  }
  if (end == mark + 4) {
    return false;
  }
  int value = 0;
  for (size_t i = mark + 4; i < end; ++i) {
    value = value * 10 + (key[i] - '0');
  }
  group = std::string(key.substr(0, mark)) + "\x1f" + std::string(key.substr(end));
  replica = value;
  return true;
}

// Conservative one-to-many candidate mining. A candidate exists only when a
// unique one-sided N-bit reference flop faces a unique, contiguous group of N
// one-bit implementation loop replicas. The spelling proposes a relation; it
// does NOT justify it. The inductive step and reset-reachable BMC base are both
// proved before the portfolio may turn it into a full equivalence result.
std::vector<Packed_scalar_bridge> infer_packed_scalar_bridges(const Io_name_map<int>& ref_side, const Io_name_map<int>& impl_side,
                                                              const Io_name_map<uint64_t>& impl_order, const Io_name_map<std::string>& impl_raw,
                                                              const Io_name_map<int32_t>& ref_lsb, const std::vector<livehd::state_match::Register_projection>& hints) {
  std::map<std::string, std::map<int, std::string>> groups;
  for (const auto& [key, width] : impl_side) {
    if (width != 1 || ref_side.contains(key)) {
      continue;
    }
    std::string group;
    int replica = 0;
    if (split_loop_replica_key(key, group, replica)) {
      groups[group].emplace(replica, key);
    }
  }

  std::map<int, std::vector<std::vector<std::string>>> groups_by_width;
  for (const auto& [group, members] : groups) {
    if (members.size() < 2) {
      continue;
    }
    int expected = members.begin()->first;
    std::vector<std::string> bits;
    for (const auto& [replica, key] : members) {
      if (replica != expected++) {
        bits.clear();
        break;
      }
      bits.push_back(key);
    }
    if (!bits.empty()) {
      groups_by_width[static_cast<int>(bits.size())].push_back(std::move(bits));
    }
  }

  std::map<int, std::vector<std::string>> wide_by_width;
  for (const auto& [key, width] : ref_side) {
    if (width > 1 && !impl_side.contains(key)) {
      wide_by_width[width].push_back(key);
    }
  }

  std::vector<Packed_scalar_bridge> out;
  for (auto& [width, scalar_groups] : groups_by_width) {
    auto wit = wide_by_width.find(width);
    if (scalar_groups.size() != 1 || wit == wide_by_width.end() || wit->second.size() != 1) {
      continue;  // an arbitrary choice among same-shaped groups is not a correspondence
    }
    out.push_back(Packed_scalar_bridge{wit->second.front(), std::move(scalar_groups.front()), false, {}});
  }

  // The same candidate miner feeds semdiff's report and LEC's solver. Shape
  // proposes a relation; the induction and reset-reachable base prove it.
  std::vector<livehd::state_match::Register_name> ref_registers, impl_registers;
  for (const auto& [key, width] : ref_side) {
    ref_registers.push_back({key, key, width, register_lsb(ref_lsb, key)});
  }
  for (const auto& [key, width] : impl_side) {
    auto raw = impl_raw.find(key);
    impl_registers.push_back({key, raw == impl_raw.end() ? key : canon_flop_name(raw->second), width});
  }
  std::set<std::string> already_bridged;
  for (const auto& bridge : out) {
    already_bridged.insert(bridge.wide_key);
  }
  for (auto& projection : livehd::state_match::renamed_register_projections(ref_registers, impl_registers, '_', already_bridged)) {
    out.push_back(Packed_scalar_bridge{std::move(projection.wide_key), std::move(projection.bit_keys), false, {}});
  }

  // Reuse proposals made before hierarchy preparation as well. The encoder's
  // names may differ from the graph's raw hierarchy, so resolve and revalidate
  // every retained bit against the state that will actually enter the proof.
  for (const auto& hint : hints) {
    const auto wide = canon_flop_name(hint.wide_key);
    if (!ref_side.contains(wide) || hint.bit_keys.size() != static_cast<size_t>(ref_side.at(wide))
        || std::any_of(out.begin(), out.end(), [&](const auto& bridge) { return bridge.wide_key == wide; })) {
      continue;
    }
    std::vector<std::string> bits(hint.bit_keys.size());
    std::set<std::string> seen;
    bool valid = true;
    for (size_t i = 0; i < bits.size(); ++i) {
      if (hint.bit_keys[i].empty()) {
        continue;
      }
      bits[i] = canon_flop_name(hint.bit_keys[i]);
      if (!impl_side.contains(bits[i]) || impl_side.at(bits[i]) != 1 || !seen.insert(bits[i]).second) {
        valid = false;
        break;
      }
    }
    if (valid && !seen.empty()) {
      out.push_back(Packed_scalar_bridge{wide, std::move(bits), false, {}});
    }
  }

  // Standard-cell mapping names bit i of a register `<source-register>[i]`
  // (core/bus_name.hpp) rather than the loop-replica spelling above. The
  // EXACT-base form (`data[0]..data[N-1]` against a ref `data`) is already
  // related by the ordinary bit-blast bridge and is not re-proposed here, but a
  // flattened implementation may retain a hierarchy prefix that the source
  // front-end did not (`child_data[0]` versus packed `data`). Admit that
  // suffix relation only when it selects one complete, contiguous group of
  // exactly N bits AND that group could serve no OTHER
  // reference key. This remains an UNCERTAIN bridge: the caller requires both an
  // inductive transition proof and a reset-reachable base proof before it can
  // contribute to PROVEN.
  auto indexed = indexed_registers(impl_side, ref_side, impl_raw);
  // A wide key the loop-replica pass above already bridged is spoken for: a
  // second relation would map the same reference bits onto two scalar groups.
  std::set<std::string> bridged_wides;
  for (const auto& b : out) {
    bridged_wides.insert(b.wide_key);
  }
  // Walk the GROUPS and enumerate each base's own `_`-delimited suffixes (a
  // handful per name) rather than testing every reference key against every
  // group: the latter is quadratic in the state-key count and allocated a
  // `"_" + wide` temporary per pair. BOTH directions must be unique -- a group
  // that could serve two reference keys (`u_w_data[0..7]` fits `data` and
  // `w_data`), or a reference key with two candidate groups, is an arbitrary
  // choice and not a correspondence. `std::map` keeps the emitted bridge order
  // independent of hash iteration order.
  std::map<std::string, std::vector<std::string>> wide_to_bases;  // ref wide -> candidate group bases
  std::map<std::string, int> base_claims;                         // group base -> ref wides it could serve
  for (const auto& [base, members] : indexed) {
    const auto n = static_cast<int>(members.bits.size());
    if (members.broken || n <= 1) {
      continue;
    }
    for (size_t p = base.find('_'); p != std::string::npos; p = base.find('_', p + 1)) {
      std::string wide = base.substr(p + 1);
      auto wit = ref_side.find(wide);
      if (wit == ref_side.end() || wit->second != n || impl_side.contains(wide) || bridged_wides.contains(wide)) {
        continue;
      }
      if (!livehd::state_match::fits_register(n, register_lsb(ref_lsb, wide), members.bits)) {
        continue;
      }
      ++base_claims[base];
      wide_to_bases[wide].push_back(base);
    }
  }
  for (const auto& [wide, bases] : wide_to_bases) {
    if (bases.size() != 1 || base_claims.at(bases.front()) != 1) {
      continue;  // ambiguous in one direction or the other
    }
    const auto& base = bases.front();
    auto bits = indexed.at(base).take_bits(ref_side.at(wide), register_lsb(ref_lsb, wide));
    const auto prefix = std::string_view(base).substr(0, base.size() - wide.size() - 1);
    out.push_back(Packed_scalar_bridge{wide, std::move(bits), is_synthetic_partition_prefix(prefix), {}});
  }
  // Tuple scalarization retains the aggregate name as each field's prefix.
  // Declaration order proposes an MSB-first field layout; it is NOT an
  // assumption about named-tuple bit ordering. Like loop-replica guesses,
  // this relation must pass both induction and a reset-reachable base check.
  std::set<std::string> used_fields;
  for (const auto& bridge : out) {
    used_fields.insert(bridge.bit_keys.begin(), bridge.bit_keys.end());
    bridged_wides.insert(bridge.wide_key);
  }
  std::map<std::string, std::vector<std::string>> field_groups;
  for (const auto& [field, width] : impl_side) {
    if (width < 1 || ref_side.contains(field) || used_fields.contains(field)) {
      continue;
    }
    std::vector<std::string> owners;
    for (size_t pos = field.find('_'); pos != std::string::npos; pos = field.find('_', pos + 1)) {
      const auto base = field.substr(0, pos);
      if (const auto it = ref_side.find(base); it != ref_side.end() && it->second > width && !impl_side.contains(base) && !bridged_wides.contains(base)) {
        owners.push_back(base);
      }
    }
    if (owners.size() == 1) {
      field_groups[owners.front()].push_back(field);
    }
  }
  for (auto& [wide, fields] : field_groups) {
    int64_t total = 0;
    bool complete = fields.size() > 1;
    for (const auto& field : fields) {
      total += impl_side.at(field);
      complete = complete && impl_order.contains(field);
    }
    if (!complete || total != ref_side.at(wide)) {
      continue;
    }
    std::sort(fields.begin(), fields.end(),
              [&](const auto& x, const auto& y) { return impl_order.at(x) != impl_order.at(y) ? impl_order.at(x) > impl_order.at(y) : x < y; });
    Packed_scalar_bridge bridge{wide, fields, false, {}};
    for (const auto& field : fields) {
      bridge.widths.push_back(impl_side.at(field));
    }
    out.push_back(std::move(bridge));
  }

  return out;
}

}  // namespace

bool io_bundle_split(hhds::Graph* ref, hhds::Graph* impl) { return !detect_port_bundles(ref, impl).empty(); }

namespace {

// Input ports of a definition that NOTHING it outputs depends on: no path from
// the port, through logic, state (flops, memories) or nested instances, to any
// output pin. One backward liveness walk per body from its output pins, so it
// is linear in the body. Conservative in the sound direction -- every doubt
// keeps a port LIVE: a reached node makes all of its inputs live, a nested
// instance with no body (a blackbox, a --lib cell) or a replicated loop site
// keeps all of its inputs live, a recursion keeps all live; a nested instance
// with a body keeps live the inputs its own body does not prove dead. Property
// markers (assert/assume/lgundef) drive nothing an output reads, so they are
// never reached.
class Def_dead_inputs {
public:
  // Port ids of `g`'s inputs that reach no output of `g`.
  const absl::flat_hash_set<hhds::Port_id>& of(hhds::Graph* g) {
    if (auto it = memo_.find(g); it != memo_.end()) {
      return it->second;
    }
    absl::flat_hash_set<hhds::Port_id> dead;
    if (g != nullptr && g->get_io() != nullptr && busy_.insert(g).second) {
      dead = compute(g);
      busy_.erase(g);
    }
    // (A def re-entered through itself computes nothing above: every port live.)
    return memo_.emplace(g, std::move(dead)).first->second;
  }

  // The same set by port NAME.
  absl::flat_hash_set<std::string> names_of(hhds::Graph* g) {
    absl::flat_hash_set<std::string> out;
    const auto& dead = of(g);
    if (!dead.empty()) {
      for (const auto& d : g->get_io()->get_input_pin_decls()) {
        if (dead.contains(d.port_id)) {
          out.insert(d.name);
        }
      }
    }
    return out;
  }

private:
  absl::flat_hash_set<hhds::Port_id> compute(hhds::Graph* g) {
    absl::flat_hash_set<hhds::Class_index> live_drivers;  // driver pins some live sink reads
    absl::flat_hash_set<hhds::Class_index> live_nodes;
    std::vector<hhds::Pin_class> stk;  // live sink pins to resolve
    for (auto sink : g->get_output_node().inp_sorted_pins()) {
      stk.push_back(sink);
    }
    while (!stk.empty()) {
      const auto sink = stk.back();
      stk.pop_back();
      // EVERY driver: a sink may legitimately have several (a compact loop's
      // carry-in -- its external seed plus its own carry-out), and
      // get_driver_pin() asserts on exactly one. Each is live.
      for (const auto& drv : sink.get_driver_pins()) {
        if (drv.is_invalid() || !live_drivers.insert(drv.get_class_index()).second) {
          continue;
        }
        if (graph_util::is_graph_input_pin(drv) || drv.is_const()) {
          continue;
        }
        const auto m = drv.get_master_node();
        if (!live_nodes.insert(m.get_class_index()).second) {
          continue;
        }
        const absl::flat_hash_set<hhds::Port_id>* child_dead = nullptr;
        if (graph_util::type_op_of(m) == Ntype_op::Sub && !m.is_loop_subnode()) {
          if (auto cg = m.get_subnode_graph(); cg) {
            child_dead = &of(cg.get());
          }
        }
        for (auto in : m.inp_sorted_pins()) {
          if (child_dead != nullptr && child_dead->contains(in.get_port_id())) {
            continue;  // the nested body proves this input reaches none of its outputs
          }
          stk.push_back(in);
        }
      }
    }
    absl::flat_hash_set<hhds::Port_id> dead;
    for (const auto& d : g->get_io()->get_input_pin_decls()) {
      const auto pin = g->get_input_pin(d.name);
      if (!pin.is_invalid() && !live_drivers.contains(pin.get_class_index())) {
        dead.insert(d.port_id);
      }
    }
    return dead;
  }

  // Node-based: of() hands out references that must survive later inserts
  // (compute() holds a child's set while it recurses into other children).
  std::unordered_map<const hhds::Graph*, absl::flat_hash_set<hhds::Port_id>> memo_;
  absl::flat_hash_set<const hhds::Graph*> busy_;
};

// An isolated worker process sends its answer through this and exits. A query
// whose result nobody edits (Lec_options::_final_query) calls it from inside the
// engine: destroying the terms of a long unrolling took a quarter of the run
// (fpu: 6.5 s of 27 s), and the exit frees them at once.
struct Worker_deliver {
  pid_t pid = 0;  // the worker itself: a process it forks must not answer for it
  std::function<void(const Query_result&)> send;
};
Worker_deliver g_worker_deliver;
void deliver_final(const Lec_options& opts, const Query_result& r) {
  if (opts._final_query && g_worker_deliver.send && g_worker_deliver.pid == ::getpid()) {
    g_worker_deliver.send(r);
  }
}

}  // namespace

// The real engine. `acc` is the caller-owned cvc5 statistics accumulator
// (lhd.stats): NULL when stats are off, which makes every Solve_probe /
// Stats_guard / capture_cvc5_stats call below a no-op, so no call site needs an
// `if (stats)` guard and the off path costs nothing. The public prove_equal()
// wrapper below owns the accumulator and merges it into the result -- it must
// NOT be a destructor mutating the returned object, because NRVO is permitted
// but not guaranteed; the engine writes through this pointer instead.
static Query_result prove_equal_impl(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                                     Cvc5_stats* acc) {
  const auto query_start = livehd::work_clock::now();
  Query_result res;
  res.detail = "solver=" + opts.solver + " (cvc5 direct, flop-cut inductive miter)";
  res.engine = opts.engine;  // the auto portfolio overrides this with the winning engine
  const bool impl_x_free = opts.impl_x == "free";  // the implementation's own '?' bits are free values

  // Top-level ports the two sides declare at different widths, so the shared
  // symbol is the narrower declaration extended into the wider one (see
  // Top_in). The verdict has to say so: a PROVEN that rests on this does not
  // cover the values only the wider port admits. Disclosure is unconditional;
  // it qualifies the proof without changing its verdict.
  absl::flat_hash_set<std::string> reconciled_ports;
  absl::flat_hash_map<std::string, std::pair<int64_t, int64_t>> ranged_ports;  // inputs held to their declared range
  // Idempotent by INSPECTING res.detail rather than by a latch: THREE engine
  // arms ASSIGN res.detail rather than appending to it -- bmc, phase-step
  // induction, and phase-inductive -- and an assignment would silently drop a
  // latched disclosure. Re-call this after any such assignment. (Inspection
  // also cannot rescue itself: the assignment wipes the substring it looks
  // for, which is exactly why each arm needs its own call.)
  auto disclose_reconciled = [&]() {
    if (!ranged_ports.empty() && res.detail.find("hold their declared range") == std::string::npos) {
      res.detail += declared_range_disclosure(ranged_ports);
    }
    if (reconciled_ports.empty() || res.detail.find("width/sign reconciled") != std::string::npos) {
      return;
    }
    std::vector<std::string> names(reconciled_ports.begin(), reconciled_ports.end());
    std::sort(names.begin(), names.end());
    res.detail += "; width/sign reconciled on top port(s) ";
    for (size_t i = 0; i < names.size(); ++i) {
      res.detail += (i != 0 ? "," : "") + names[i];
    }
    res.detail += " (the two sides declare them at different widths; the shared input is the narrower "
                  "declaration extended by its own sign), so a verdict here does not cover values only the wider "
                  "side admits";
  };

  if (opts.solver != "cvc5") {
    res.verdict = Verdict::Undecided;
    res.detail += "; solver backend '" + opts.solver + "' not built (cvc5 only): the selected solver cannot check this functionality";
    return res;
  }

  // ── Tier-2 uncertain-pair discipline ──────────────────────────────
  // Speculative pairs are merged into `match` for one full solve (any engine /
  // the whole portfolio), then the verdict is post-processed per the settled
  // rules — see Lec_options::uncertain_match. The recursion is bounded: the
  // inner calls carry an empty uncertain set.
  if (!opts.uncertain_match.empty()) {
    const std::string tag = std::to_string(opts.uncertain_match.size()) + " uncertain tier-2 pair(s)";
    Lec_options applied = opts;
    applied.uncertain_match.clear();
    applied._final_query = false;
    applied.match.insert(applied.match.end(), opts.uncertain_match.begin(), opts.uncertain_match.end());
    if (opts._refute_only && opts._work_end != livehd::work_clock::time_point{}) {
      const auto now = livehd::work_clock::now();
      applied._work_end = now + (opts._work_end - now) / 2;  // a mismatch is worth nothing without the pair-free run below
    }
    Query_result r = prove_equal(ref, impl, applied, sub_lib);
    if (r.verdict == Verdict::Refuted) {
      // REFUTED under speculative pairs is never final: the alias set also
      // shapes transition semantics (shared s0 symbols, the reset-prologue
      // bank hold, the mem<->flop-bank bridge), so the CEX may be an artifact
      // of a wrong pair. Drop ALL pairs, re-solve ONCE: a pair-free re-refute
      // is a real FAIL; anything else ceilings at Unknown (dropping any pair
      // already made the correspondence incomplete — no CEGAR).
      Lec_options bare = opts;
      bare.uncertain_match.clear();
      bare._final_query = false;
      Query_result rf = prove_equal(ref, impl, bare, sub_lib);
      // The pairs-applied solve `r` is discarded as a verdict, but it was a full
      // cvc5 run: carry its accounting onto the confirming result either way.
      rf.cvc5 += r.cvc5;
      if (rf.verdict != Verdict::Undecided) {
        rf.detail = "tier-2 confirm (REFUTED under " + tag + "; dropped all, re-solved pair-free): " + rf.detail;
        return rf;
      }
      // The pair-applied CEX may rest on a wrong speculative pair, so it is not a
      // verdict; the pair-free re-solve's OWN cause decides (its limit stays a
      // TIMEOUT, its refusal REFUTED-unsupported, ...).
      rf.cause_detail = rf.cause_detail.empty() ? rf.detail : rf.cause_detail;
      rf.detail       = "REFUTED under " + tag + " but the pair-free re-solve stayed undecided (a speculative pair may be "
                        "wrong; supply formal.lec.match to pin the pairs): "
                + rf.detail;
      return rf;
    }
    r.uncertain_pairs_used = opts.uncertain_match;
    if (r.verdict == Verdict::Proven && r.output_checks > 0) {
      // A bmc Proven is BOUNDED; with speculative pairs applied the shared-s0
      // constraints can mask a real bounded CEX (a false PASS). Before
      // suppressing it, retry BMC with the speculative aliases removed. A real
      // reset establishes the state relation through the existing after_reset
      // prologue. If this subblock has no reset, initialize otherwise-unreset
      // reference state as tracked '?' (or both sides to canonical zero under
      // gold_x=zero), matching the no-reset hardware contract instead of asking
      // an adversarial independent initial state to manufacture a difference.
      //
      // Do not do this for just_reset/free_toreset/full: this recovery is the
      // normal post-reset trace proof, and silently changing a user-selected
      // phase would change the contract. `full` reaches its own two explicit
      // BMC stages when requested directly; auto's speculative recovery remains
      // deliberately narrow.
      if (opts.phase == "after_reset") {
        Lec_options reset_bmc = opts;
        reset_bmc.uncertain_match.clear();
        reset_bmc.engine = "bmc";
        reset_bmc._init_no_reset = true;
        reset_bmc._final_query = false;
        Query_result rf = prove_equal(ref, impl, reset_bmc, sub_lib);
        rf.cvc5 += r.cvc5;  // the speculative ind|bmc portfolio really ran too
        if (rf.verdict == Verdict::Refuted) {
          rf.detail = "pair-free BMC from reset/no-reset initialization (dropped " + tag + "): " + rf.detail;
          return rf;
        }
        Query_result bp;
        if (try_bounded_proven(rf, bp)) {
          bp.step_cex = r.step_cex;  // the speculative portfolio's ind leg is the one that saw the step CEX
          bp.detail = "pair-free BMC from reset/no-reset initialization (dropped " + tag + "): " + bp.detail;
          return bp;
        }
        // Keep the original suppressed result because it explains why the
        // speculative proof was unusable; append the pair-free leg's concrete
        // reason and retain its accounting.
        r.cvc5 = rf.cvc5;
        r.detail += "; pair-free reset/no-reset BMC also undecided: " + rf.detail;
        // The pair-free leg is the only attempt that could decide it: its own
        // cause (a TIMEOUT stays TIMEOUT-budget) is the outcome.
        r.cause_detail = rf.cause_detail.empty() ? rf.detail : rf.cause_detail;
      } else {
        // The phase option forbids the pair-free after_reset retry that would
        // decide this suppressed bounded pass.
        r.detail += "; formal.phase=" + opts.phase + " runs no pair-free after_reset retry (escalation disabled)";
      }
      // No pair-free proof: keep the conservative suppression.
      r.verdict = Verdict::Undecided;
      r.detail  = "bounded bmc PASS suppressed under " + tag + " (shared-s0 over-constraint could mask a bounded CEX; "
                  "only an unbounded inductive proof or a pair-free BMC proof from reset/no-reset initialization is "
                  "accepted with speculative pairs): "
                + r.detail;
      return r;
    }
    if (r.verdict == Verdict::Proven) {
      r.detail = "PROVEN with " + tag + " applied (self-certifying: an inductive, output-implying, initially-true "
                 "relation certifies equivalence): "
               + r.detail;
    } else {
      r.detail += "; (" + tag + " applied; undecided -> no retry)";
    }
    return r;
  }

  // `auto` = parallel portfolio: race the inductive miter and BMC as two forked
  // workers and take the first trustworthy verdict (inductive-Proven => PASS,
  // BMC-Refuted => FAIL; everything else is a hint / bounded / inconclusive).
  // Must short-circuit BEFORE any cvc5 TermManager exists in this process, so the
  // children fork from a clean state and each build their own solver.
  if (opts.engine == "auto" || (!is_sampled(opts.effort) && opts.portfolio != "auto")) {
    return run_auto_portfolio(ref, impl, opts, sub_lib);
  }

  // `full` = require equivalence in BOTH the during-reset (just_reset) and the
  // free-running (after_reset) windows. Run them as two self-contained sub-queries
  // (each builds its own cvc5 solver, so they are independent) and AND the
  // verdicts. Sequential + short-circuit: a bring-up bug usually trips just_reset
  // first, and skipping the after_reset solve once it has already failed is faster
  // than running both. They could run on two threads (hhds reads are thread-safe),
  // but cvc5's cross-instance thread-safety is unverified, so we keep it serial.
  if (opts.engine == "bmc" && opts.phase == "full") {
    Lec_options o1 = opts;
    o1.phase = "just_reset";
    o1._final_query = false;
    Query_result r1 = prove_equal(ref, impl, o1, sub_lib);
    if (r1.verdict != Verdict::Proven) {
      r1.detail = "full / just_reset stage: " + r1.detail;
      return r1;
    }
    Lec_options o2 = opts;
    o2.phase = "after_reset";
    o2._final_query = false;
    Query_result r2 = prove_equal(ref, impl, o2, sub_lib);
    r2.detail = (r2.verdict == Verdict::Proven ? "full: equivalent in BOTH just_reset and after_reset; after_reset stage: "
                                               : "full / after_reset stage (just_reset already PROVEN): ")
                + r2.detail;
    r2.cvc5 += r1.cvc5;  // the just_reset stage's solver ran too; r2 keeps its own
    return r2;
  }

  // Explicit state-correspondence (formal.lec.match): canon(impl_name) -> canon(ref_name),
  // so a flop the user paired with a differently-named flop on the other design
  // collapses onto one shared cut key (the ref-side canon). `eff(hier)` is the
  // canonical key used everywhere a flop is keyed (shared symbols + encoder).
  Io_name_map<std::string> name_alias;
  for (const auto& [ref_name, impl_name] : opts.match) {
    std::string rc = canon_flop_name(ref_name);
    std::string ic = canon_flop_name(impl_name);
    if (!ic.empty() && ic != rc) {
      name_alias[ic] = rc;
    }
  }
  auto eff = [&](std::string_view hier) -> std::string {
    std::string c = canon_flop_name(hier);
    if (auto it = name_alias.find(c); it != name_alias.end()) {
      return it->second;
    }
    return c;
  };

  // Def-name canonicalization across front-ends. A def's FULL callee name
  // embeds its front-end namespace (Pyrope "file.entity" vs slang's flat
  // "entity"), so the SAME module never carries the same full name on a
  // cross-front-end pair. Every cross-design def match below (the collapse
  // set, the box-correspondence def key) therefore works on the ENTITY (the
  // post-'.' tail) — but only when that entity names exactly ONE def within
  // its design: two same-entity defs from different files would alias, and a
  // mispaired box is a false-PROVEN hazard. An ambiguous entity keeps the
  // full name; its pairing degrades to one-sided obligations, which the
  // miters already gate to inconclusive (never a Proven/Refuted).
  auto entity_of = [](std::string_view name) { return str_tools::canonical_entity_name(name); };
  // Per design: entity -> the unique full callee name, or "" when ambiguous.
  absl::flat_hash_map<std::string, std::string> ref_ent_uniq, impl_ent_uniq;
  for (auto* g : {ref, impl}) {
    absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>> ents;
    for (auto node : g->grouped_hierarchy().nodes()) {  // set-valued map build: order-free
      if (graph_util::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      auto sio = node.get_subnode_io();
      if (sio == nullptr) {
        continue;
      }
      std::string full(sio->get_name());
      ents[entity_of(full)].insert(std::move(full));
    }
    auto& uniq = g == ref ? ref_ent_uniq : impl_ent_uniq;
    for (auto& [e, fulls] : ents) {
      uniq[e] = fulls.size() == 1 ? *fulls.begin() : std::string{};
    }
  }
  auto canon_def = [&](bool in_ref, std::string_view full) -> std::string {
    const auto& uniq = in_ref ? ref_ent_uniq : impl_ent_uniq;
    std::string e = entity_of(full);
    if (auto it = uniq.find(e); it != uniq.end() && it->second == full) {
      return e;  // unique within this design -> the entity is the cross-design key
    }
    return std::string(full);
  };

  // Proven-module collapse set (formal.lec.collapse): def-NAMES forced to the blackbox
  // path (case-sensitive). Applied identically by the encoder (skip flatten)
  // and the box-correspondence builder below (pre-build the boxes' shared symbols).
  // A requested def resolves by ANY of its spellings (canonical entity or a
  // side's full name); all spellings are inserted so the encoder's exact
  // per-side name match keeps working on both designs.
  Io_name_map<bool> collapse_defs;
  for (const auto& d : opts.collapse) {
    if (!d.empty()) {
      collapse_defs[d] = true;
    }
  }
  for (const auto& d : opts.collapse) {
    if (d.empty()) {
      continue;
    }
    const std::string e = entity_of(d);
    const auto rit = ref_ent_uniq.find(e);
    const auto iit = impl_ent_uniq.find(e);
    const std::string rf = rit != ref_ent_uniq.end() ? rit->second : std::string{};
    const std::string im = iit != impl_ent_uniq.end() ? iit->second : std::string{};
    if (d == e || d == rf || d == im) {  // d names the (side-)unique entity e
      collapse_defs[e] = true;
      if (!rf.empty()) {
        collapse_defs[rf] = true;
      }
      if (!im.empty()) {
        collapse_defs[im] = true;
      }
    }
  }
  const Io_name_map<bool>* collapse_ptr = collapse_defs.empty() ? nullptr : &collapse_defs;

  // CLOCK IDENTITY (suggestions6 1.1): see Encoder::set_force_multi_clock. A
  // clock name counts only when BOTH designs have an input of that name, so a
  // single clock spelled `clk` on one side and `clock` on the other stays one
  // clock. The port's TYPE (Clock/Reset vs U1) plays no part: it is the net.
  bool force_multi_clock = false;
  auto in_names = [](hhds::Graph* g) {
    absl::flat_hash_set<std::string> names;
    for (const auto& d : g->get_io()->get_input_pin_decls()) {
      names.insert(std::string(d.name));
    }
    return names;
  };
  const auto clk_ref_in = in_names(ref);
  const auto clk_impl_in = in_names(impl);
  // A clock on bit k>0 of a bus input is named `bus[k]` (encode.cpp Clk_root,
  // and a phase-schedule root): the INPUT it must exist on is `bus`.
  auto input_of = [](const std::string& n) -> std::string {
    if (n.empty() || n.back() != ']') {
      return n;
    }
    const auto lb = n.rfind('[');
    if (lb == std::string::npos || lb + 2 > n.size() - 1
        || !std::all_of(n.begin() + static_cast<std::ptrdiff_t>(lb) + 1, n.end() - 1, [](char c) { return c >= '0' && c <= '9'; })) {
      return n;
    }
    return n.substr(0, lb);
  };
  // PHASE-SCHEDULE ROOT AGREEMENT. A single-root plan OWNS its flops and commits
  // them on the schedule, never reading the clock's value, so the two sides
  // share one time base by construction. That is right only when they are
  // clocked by the SAME root: ref on `clk` and impl on `clkx` (both inputs on
  // both sides), or on `clks` vs `clks[1]`, are two different clocks, and
  // scheduling both on one microstep sequence PROVED a design whose every flop
  // moved to another clock. Same identity rule as force_multi_clock: a root
  // counts only when its input exists on BOTH sides, so one clock spelled `clk`
  // here and `clock` there stays one clock. Returns the refusal text, or "".
  auto plan_root_clash = [&](const Phase_plan& rp, const Phase_plan& ip) -> std::string {
    if (rp.multi_root() || ip.multi_root() || rp.root_clock.empty() || ip.root_clock.empty() || rp.root_clock == ip.root_clock) {
      return {};
    }
    // Two namespaces. A root that is an input of THIS side's def is the def's
    // own port (no forest row, or the def is the top): it counts when that
    // input exists on both defs. Otherwise a CLOCK FOREST named it, and a forest
    // root is an input of that side's selected TOP, never of the child being
    // proven per def (hierarchical LEC): it counts when both TOPS declare it.
    // Testing a forest root against the child's ports found nothing, so a child
    // clocked from top `c0` (port `a`) on one side and `c1` (port `b`) on the
    // other was scheduled as one clock and PROVEN. A mixed pair (one side's own
    // port, the other a forest root) names two namespaces and asserts nothing.
    const auto rin = input_of(rp.root_clock);
    const auto iin = input_of(ip.root_clock);
    const bool ref_local = clk_ref_in.contains(rin);
    const bool imp_local = clk_impl_in.contains(iin);
    bool clash = false;
    if (ref_local && imp_local) {
      clash = clk_impl_in.contains(rin) && clk_ref_in.contains(iin);
    } else if (!ref_local && !imp_local) {
      const auto& tops = opts.clock_forest.top_inputs_both;
      clash = tops.contains(rin) && tops.contains(iin);
    }
    if (!clash) {
      return {};
    }
    return "the ref side is scheduled on clock `" + rp.root_clock + "` but the impl side on `" + ip.root_clock
           + "`; both are inputs of both designs, so they are two different clocks and one microstep sequence "
             "cannot order them";
  };
  {
    const auto& ref_in = clk_ref_in;
    const auto& impl_in = clk_impl_in;
    const auto ref_ck = design_clock_inputs(ref, collapse_ptr);
    const auto impl_ck = design_clock_inputs(impl, collapse_ptr);
    if (ref_ck != impl_ck) {
      absl::flat_hash_set<std::string> common;
      for (const auto* ck : {&ref_ck, &impl_ck}) {
        for (const auto& n : *ck) {
          if (ref_in.contains(input_of(n)) && impl_in.contains(input_of(n))) {
            common.insert(n);
          }
        }
      }
      force_multi_clock = common.size() >= 2;
    }
  }
  if (livehd::debug::env<"LHD_LEC_DUMP_COLLAPSE">() != nullptr) {
    // Debug-only: the expanded collapse set and each side's entity resolution
    // for it, then (scan_boxes below) every Sub instance's box decision.
    for (const auto& d : opts.collapse) {
      const std::string e = entity_of(d);
      auto r = ref_ent_uniq.find(e);
      auto i = impl_ent_uniq.find(e);
      std::fprintf(stderr, "[LEC_COLLAPSE] requested '%s' entity '%s' ref_uniq='%s' impl_uniq='%s'\n", d.c_str(), e.c_str(),
                   r == ref_ent_uniq.end() ? "<absent>" : r->second.c_str(), i == impl_ent_uniq.end() ? "<absent>" : i->second.c_str());
    }
    for (const auto& [k, v] : collapse_defs) {
      std::fprintf(stderr, "[LEC_COLLAPSE] set '%s'\n", k.c_str());
    }
  }

  // cvc5 solve-insight instrumentation (lhd.stats). The DECLARATION ORDER of
  // these four lines is mandatory and load-bearing (verified empirically; none
  // of it is documented in cvc5.h):
  //   * Solve_probe BEFORE the Solver -- the plugin must OUTLIVE it, or the
  //     destruction order SIGSEGVs.
  //   * attach() BEFORE any assertFormula/push -- cvc5 throws "Cannot add plugin
  //     after the solver has been fully initialized" otherwise.
  //   * Stats_guard AFTER the Solver -- its dtor snapshots getStatistics(), so it
  //     must run while the solver is still alive.
  // The guard exists (rather than a capture before each `return`) because this
  // function has 21 return points past this line; a tail capture would silently
  // miss most of them. A null `acc` makes all three no-ops.
  Query_terms query_terms(acc == nullptr && race_detail::in_worker());  // the probe of a run with statistics may not outlive this query
  cvc5::TermManager& tm = query_terms.tm();
  Solve_probe probe(tm, is_sampled(opts.effort) ? nullptr : acc);
  Fresh_solver solver(
      tm, [&](cvc5::Solver& fresh) { probe.attach(fresh); },
      [&](const cvc5::Solver& finished) {
        if (acc != nullptr) {
          capture_cvc5_stats(finished, acc);
          ++acc->solvers;
        }
        probe.drain();
      });
  solver.set_keeper(query_terms.keeper());

  solver.set_base_slicing(opts.engine == "bmc" && !is_sampled(opts.effort) && opts.decompose != "false" && opts.decompose != "off" && opts.decompose != "0");
  const auto query_deadline = opts._work_end != livehd::work_clock::time_point{} ? opts._work_end
                              : opts.work_budget > 0                             ? query_start + std::chrono::seconds(opts.work_budget)
                                                                                 : livehd::work_clock::time_point{};
  solver.set_deadline(query_deadline);
  // Subnode Gids of collapsed leaves, so the inductive/BMC flop collection
  // below can skip descending into them (their state is the box's, not a set of
  // internal flop cuts). Scanned HIERARCHICALLY (a nested-only collapse
  // instance would be missed by a top-level scan — the encoder's own opaque
  // scan matches). gids are name-hash stable across designs.
  ankerl::unordered_dense::set<hhds::Gid> collapse_gids;
  if (collapse_ptr != nullptr) {
    for (auto* g : {ref, impl}) {
      // fast_hier: a gid set build. Like the encoder's own scan, this DISCOVERS
      // the opaque set, so it must descend everywhere (the scope below is armed
      // from its result).
      for (auto node : g->grouped_hierarchy().nodes()) {
        if (graph_util::type_op_of(node) != Ntype_op::Sub) {
          continue;
        }
        auto sio = node.get_subnode_io();
        if (sio != nullptr && collapse_ptr->count(std::string(sio->get_name())) > 0) {
          collapse_gids.insert(node.get_subnode_gid());
        }
      }
    }
  }
  const ankerl::unordered_dense::set<hhds::Gid>* collapse_gids_ptr = collapse_gids.empty() ? nullptr : &collapse_gids;

  // State ordering only ranks visible flop cuts; proven boxes own their state.
  Io_name_map<uint64_t> impl_state_order;
  for (auto node : impl->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
    if (graph_util::type_op_of(node) == Ntype_op::Flop) {
      impl_state_order.emplace(eff(node.get_hier_name()), static_cast<uint64_t>(node.get_debug_nid()));
    }
  }

  // ── Box correspondence (collapsed / blackbox Sub instances) ────────────────
  // ONE hierarchical walk per design enumerates every Sub the encoder will treat
  // as a box — the encoder's own scope (collapsed leaves opaque) and its exact
  // blackbox predicate — and records it under its structural node key. Products:
  //   * ref_box_keys / impl_box_keys: box_node_key -> cross-design correspondence
  //     key "<defname>#<tag>". tag is "n:<canon instance hier-name>" when that
  //     name occurs exactly ONCE on EACH side (name-first pairing: a Verilog
  //     instance name and a Pyrope ::[name=] attr both survive their front-ends
  //     onto the Sub node), else "o<idx>" over the unnamed/unmatched remainder
  //     in walk order (the legacy occurrence fallback, now only for the
  //     instances a name cannot pair). A key present on ONE side only (count
  //     mismatch) yields one-sided obligations, which the miters gate to an
  //     incomplete correspondence — never a Proven/Refuted.
  //   * comb_boxes: pairing-free per-def UFs for STATELESS collapsed leaves
  //     (see Comb_box in encode.hpp — no correspondence to get wrong).
  //   * state_boxes: shared UF symbols per STATEFUL collapsed leaf instance,
  //     keyed by the correspondence key.
  //   * shared_bbox: shared output symbols for TRUE blackboxes (unresolved defs).
  // Building all of these from one enumeration retires the old three-counter
  // scheme (encoder forward_hier vs two forward_class builders), whose drift on
  // nested boxes silently degraded a stateful box to a stateless constant one —
  // a false-PASS hazard. The encoder now hard-errors on a key it cannot find.
  struct Box_inst {
    std::string nk;     // box_node_key (per-design structural identity)
    std::string cname;  // canonicalized instance hier-name
    hhds::Occurrence_node node;
    bool in_ref;
  };
  absl::flat_hash_map<std::string, std::vector<Box_inst>> boxes_by_def;
  std::vector<std::string> box_defnames;                // insertion order (walk-deterministic)
  absl::flat_hash_map<std::string, bool> def_stateful;  // collapse defs: ANY resolvable body has state?
  absl::flat_hash_map<std::string, bool> def_has_body;  // collapse defs: ANY instance resolves a body?
  absl::flat_hash_set<const void*> scanned_bodies;      // def graphs already state-scanned
  // hhds Hier_index uniqueness is only guaranteed within ONE level of subnode
  // instantiation: two instances of the same grand-subgraph below a
  // multiply-instantiated middle def collide on gid:hier_pos:nid. A collision
  // among BOX instances would silently alias their keys/symbols and drop one
  // instance's obligations, so detect it and bail to a sound INCONCLUSIVE.
  absl::flat_hash_set<std::string> seen_ref_nk, seen_impl_nk;
  bool nk_collision = false;
  auto scan_boxes = [&](hhds::Graph* g, bool in_ref) {
    for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) == Ntype_op::Sub && livehd::debug::env<"LHD_LEC_DUMP_COLLAPSE">() != nullptr) {
        auto dsio = node.get_subnode_io();
        std::fprintf(stderr, "[LEC_COLLAPSE] %s occ-walk sub '%s' def '%s' stored_out_edges=%d\n", in_ref ? "ref " : "impl",
                     std::string(node.get_hier_name()).c_str(), dsio == nullptr ? "?" : std::string(dsio->get_name()).c_str(),
                     node.base_node().has_out_edges() ? 1 : 0);
      }
      // Match Encoder::encode's stored connectivity check. A wire to an
      // unused child input has no resolved occurrence fanout, but its
      // producer still reaches the encoder and needs a correspondence key.
      if (graph_util::type_op_of(node) != Ntype_op::Sub || !node.base_node().has_out_edges()) {
        continue;
      }
      auto sio = node.get_subnode_io();
      if (sio == nullptr) {
        continue;
      }
      std::string defname(sio->get_name());
      // The cross-design def key: entity when side-unique (a Pyrope
      // "file.entity" and a slang flat "entity" must land on ONE key for
      // their boxes to correspond), else the full per-side name.
      const std::string defkey = canon_def(in_ref, defname);
      const bool force_collapse = collapse_ptr != nullptr && collapse_ptr->count(defname) > 0;
      if (livehd::debug::env<"LHD_LEC_DUMP_COLLAPSE">() != nullptr) {
        std::fprintf(stderr, "[LEC_COLLAPSE] %s sub '%s' def '%s' key '%s' body=%d force_collapse=%d lib=%d\n", in_ref ? "ref " : "impl",
                     std::string(node.get_hier_name()).c_str(), defname.c_str(), defkey.c_str(), node.get_subnode_graph() != nullptr ? 1 : 0,
                     force_collapse ? 1 : 0, sub_lib != nullptr && sub_lib->find(node.get_subnode_gid()) != sub_lib->end() ? 1 : 0);
      }
      // Mirrors encode.cpp's Sub classification for every node THIS walk reaches:
      // a sub with a body is DESCENDED (not a box) unless force-collapsed; a
      // sub_lib-resolvable combinational def is flattened inline (not a box);
      // everything else is a box. Two deliberate non-mirrors, both sound:
      //   * The encoder's `sub_depth_ <= 32` flatten cap is NOT replicated, and
      //     cannot differ here: occurrences() descends only get_subnode_graph()
      //     (the design's OWN library), which is exactly the encoder's depth-0
      //     walk — sub_depth_ is 0 for every node reachable from here, so the cap
      //     always holds. It binds only inside the recursive sub_lib encode,
      //     whose nodes this walk cannot reach at all (next bullet).
      //   * This walk does NOT enter a sub_lib def the encoder flattens inline
      //     (that def lives in a different library, so get_subnode_graph() is
      //     null and occurrences() stops), so a blackbox NESTED inside one gets
      //     no correspondence key. It could not be given a usable one: the
      //     recursive encode() re-roots box_node_key at the DEF's gid, so two
      //     instances of that def would hand their nested box ONE key and alias
      //     two distinct instances — a false-PASS worse than the miss. The
      //     encoder instead hard-errors on the absent key ("builder/encoder walk
      //     drift"), which the engine reports as INCONCLUSIVE: a refusal, never
      //     a verdict. Widening this walk means instance-qualifying the nested
      //     key space in encode.cpp first.
      if (node.get_subnode_graph() != nullptr && !force_collapse) {
        continue;
      }
      if (!force_collapse && sub_lib != nullptr) {
        if (auto git = sub_lib->find(node.get_subnode_gid()); git != sub_lib->end() && git->second != nullptr) {
          bool lib_stateful = false;
          for (auto dn : git->second->body().nodes(hhds::Node_order::forward)) {
            auto dop = graph_util::type_op_of(dn);
            if (dop == Ntype_op::Flop || dop == Ntype_op::Fflop || dop == Ntype_op::Latch || dop == Ntype_op::Memory) {
              lib_stateful = true;
              break;
            }
          }
          if (!lib_stateful) {
            continue;  // flattened inline by the encoder
          }
        }
      }
      // Classification accumulates as an OR over ALL instances on BOTH sides:
      // pinning it to the first-scanned instance (whose body may be null while
      // the other side resolves a STATEFUL body) would route a stateful def to
      // the time-frozen shared-symbol blackbox — the stateful-degraded-to-
      // constant false-PASS this builder exists to retire.
      if (force_collapse) {
        if (auto def = node.get_subnode_graph(); def != nullptr) {
          def_has_body[defkey] = true;
          if (scanned_bodies.insert(def.get()).second) {
            for (auto dn : def->body().nodes(hhds::Node_order::forward)) {
              auto dop = graph_util::type_op_of(dn);
              if (dop == Ntype_op::Flop || dop == Ntype_op::Fflop || dop == Ntype_op::Latch || dop == Ntype_op::Memory) {
                def_stateful[defkey] = true;
                break;
              }
            }
          }
        }
      }
      if (boxes_by_def.find(defkey) == boxes_by_def.end()) {
        box_defnames.push_back(defkey);
      }
      std::string nk = box_node_key(node);
      if (!(in_ref ? seen_ref_nk : seen_impl_nk).insert(nk).second) {
        nk_collision = true;
      }
      if (livehd::debug::env<"LHD_LEC_DUMP_COLLAPSE">() != nullptr) {
        std::fprintf(stderr, "[LEC_COLLAPSE] box %s def '%s' inst '%s' (walk order %zu)\n", in_ref ? "ref " : "impl", defkey.c_str(),
                     canon_flop_name(node.get_hier_name()).c_str(), boxes_by_def[defkey].size());
      }
      // Logical names let a box under a transparent wrapper pair by name with
      // the same instance spelled flat on the other side. A transparent box
      // instance ITSELF has an empty logical name, so its siblings of one def
      // would all tie at "" and pair by walk order; name it by its unique
      // physical path instead. (Keys stay per-node either way: nothing merges.)
      std::string cname = canon_flop_name(graph_util::logical_hier_name(node.get_hier_name(), true));
      if (cname.empty()) {
        cname = std::string(node.get_hier_name());
      }
      boxes_by_def[defkey].push_back(Box_inst{std::move(nk), std::move(cname), node, in_ref});
    }
  };
  scan_boxes(ref, true);
  scan_boxes(impl, false);
  if (nk_collision) {
    Query_result r0;
    r0.verdict = Verdict::Undecided;
    r0.engine = opts.engine;
    r0.detail
        = "box-correspondence: duplicate structural node key among box instances (hhds Hier_index collides for a "
          "grand-subgraph below a multiply-instantiated middle def) — instance identity is ambiguous, so neither a "
          "proof nor a refutation would be trustworthy; prove/collapse the middle def first";
    return r0;
  }
  // A box inst's per-side FULL spelling that coincides with a DIFFERENT def's
  // canonical key would alias two defs in the by-name lookups (the collapse
  // set, the Comb_box map); def identity is then ambiguous, so bail to a
  // sound INCONCLUSIVE (same policy as the nk collision above).
  for (const auto& [defkey, insts] : boxes_by_def) {
    for (const auto& bi : insts) {
      std::string full(bi.node.get_subnode_io()->get_name());
      if (full != defkey && boxes_by_def.find(full) != boxes_by_def.end()) {
        Query_result r0;
        r0.verdict = Verdict::Undecided;
        r0.engine = opts.engine;
        r0.detail  = "box-correspondence: box def '" + full + "' collides with another def's canonical (entity) key — def "
                     "identity is ambiguous, so neither a proof nor a refutation would be trustworthy; rename one module";
        return r0;
      }
    }
  }

  // Name-first pairing per def: a canon instance name unique on BOTH sides is
  // the tag; the remainder pairs by occurrence ORDINAL. That ordinal is
  // assigned in a NATURAL (numeric-aware) sort of the canonical instance
  // names, not in the hhds occurrence walk order: the walk enumerates a rolled
  // loop's replicas by definition (`u_loop_3` before `u_loop_1`, so
  // `..__li14, __li12, __li13, __li8, ..`) while the other side lists its
  // explicit instances in source order (`levels_0_nodes_0_n, ..`), and the
  // per-ordinal pairing then tied every box to the wrong partner (a refute
  // under collapse and a slow flat confirmation on an equivalent pair). Both
  // spellings sort by their iteration numbers, which is the source order on
  // either side. It is only a correspondence hypothesis: a wrong pairing
  // refutes under collapse and is re-checked flat, never trusted.
  const auto natural_cname_less = [](const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
      const bool da = std::isdigit(static_cast<unsigned char>(a[i])) != 0;
      const bool db = std::isdigit(static_cast<unsigned char>(b[j])) != 0;
      if (da && db) {
        size_t ie = i, je = j;
        while (ie < a.size() && std::isdigit(static_cast<unsigned char>(a[ie])) != 0) {
          ++ie;
        }
        while (je < b.size() && std::isdigit(static_cast<unsigned char>(b[je])) != 0) {
          ++je;
        }
        const std::string_view na(a.data() + i, ie - i), nb(b.data() + j, je - j);
        // Compare numerically: strip leading zeros, then by length, then lexically.
        const auto sa = na.substr(std::min(na.find_first_not_of('0'), na.size() - 1));
        const auto sb = nb.substr(std::min(nb.find_first_not_of('0'), nb.size() - 1));
        if (sa.size() != sb.size()) {
          return sa.size() < sb.size();
        }
        if (sa != sb) {
          return sa < sb;
        }
        i = ie;
        j = je;
        continue;
      }
      if (a[i] != b[j]) {
        return a[i] < b[j];
      }
      ++i;
      ++j;
    }
    return a.size() - i < b.size() - j;
  };
  Io_name_map<std::string> ref_box_keys, impl_box_keys;
  for (const auto& defname : box_defnames) {
    const auto& insts = boxes_by_def[defname];
    Io_name_map<int> ref_cnt, impl_cnt;
    for (const auto& bi : insts) {
      (bi.in_ref ? ref_cnt : impl_cnt)[bi.cname]++;
    }
    std::vector<const Box_inst*> ref_rest, impl_rest;
    for (const auto& bi : insts) {
      const bool named = ref_cnt[bi.cname] == 1 && impl_cnt[bi.cname] == 1;
      if (named) {
        (bi.in_ref ? ref_box_keys : impl_box_keys)[bi.nk] = defname + "#n:" + bi.cname;
      } else {
        (bi.in_ref ? ref_rest : impl_rest).push_back(&bi);
      }
    }
    for (auto* rest : {&ref_rest, &impl_rest}) {
      std::stable_sort(rest->begin(), rest->end(), [&](const Box_inst* x, const Box_inst* y) { return natural_cname_less(x->cname, y->cname); });
      int ordinal = 0;
      for (const auto* unnamed : *rest) {
        (unnamed->in_ref ? ref_box_keys : impl_box_keys)[unnamed->nk] = defname + "#o" + std::to_string(ordinal++);
      }
    }
  }

  // Box inputs NOT owed an obligation: a PROVEN (collapsed, untrusted) child D
  // whose body on EITHER side reaches no output from input port p. D's proof
  // says D_ref(x,u) == D_impl(x,u) for every input sequence; if D_ref ignores
  // u, then D_ref(x,u_ref) == D_ref(x,u_impl) == D_impl(x,u_impl), so the shared
  // box outputs stay justified whatever the parent drives into p (symmetric for
  // D_impl). The `bbin:` compare point there checks a difference no output can
  // show -- a synthesized parent that ties an unread port to 0 while the source
  // still computes it (lhdtrack br_fifo_shared_pstatic_flops: the push ctrl
  // core's `bypass_ready` and the staging buffer's `bypass_*_unstable` with
  // bypass disabled) made a collapsed proof impossible. Keyed "<defkey>:<port>"
  // so both encoders drop the same points. A TRUSTED box keeps every input
  // obligation (owner ruling 2026-10-14: the boxed model is the contract), and
  // a body-less blackbox has nothing to inspect.
  absl::flat_hash_set<std::string> box_dead_inputs;
  // The output-side twin: a proven (collapsed, untrusted) child's output port
  // that its body on EITHER side drives with a known constant. D_impl's output
  // o is c whatever its inputs and state, and D_ref == D_impl, so D_ref's o is
  // c as well: the box output is c on both sides, not a free shared symbol (a
  // synthesized side that folded the constant into the parent -- a disabled
  // bypass's `bypass_ready` = 0 -- otherwise differs from the free symbol the
  // source still routes there). "<defkey>:<port>" -> value; bodies that drive
  // different constants (a refuted child) keep the free symbol.
  absl::flat_hash_map<std::string, int64_t> box_const_outputs;
  {
    auto trusted = [&](std::string_view full) {
      const auto ent = str_tools::canonical_entity_name(full);
      return std::ranges::any_of(opts.trust, [&](const std::string& t) { return t == full || t == ent || str_tools::canonical_entity_name(t) == ent; });
    };
    Def_dead_inputs dead_inputs;
    for (const auto& defkey : box_defnames) {
      bool skip = false;
      absl::flat_hash_set<std::string> dead;
      absl::flat_hash_map<std::string, int64_t> consts;  // port -> value; -1: the bodies disagree
      absl::flat_hash_set<const void*> seen_bodies;
      for (const auto& bi : boxes_by_def[defkey]) {
        auto sio = bi.node.get_subnode_io();
        if (sio == nullptr || trusted(sio->get_name()) || bi.node.is_loop_subnode()) {
          skip = true;
          break;
        }
        auto body = bi.node.get_subnode_graph();
        if (!body || !seen_bodies.insert(body.get()).second) {
          continue;
        }
        for (auto& p : dead_inputs.names_of(body.get())) {
          dead.insert(std::move(p));
        }
        for (const auto& d : body->get_io()->get_output_pin_decls()) {
          const auto drv = body->get_output_pin(d.name).get_driver_pin();
          if (drv.is_invalid() || !drv.is_const()) {
            continue;
          }
          const Dlop c = gu::const_of(drv);
          if (c.has_unknowns() || !c.is_just_i64() || c.to_just_i64() < 0) {
            continue;
          }
          auto [it, fresh] = consts.try_emplace(d.name, c.to_just_i64());
          if (!fresh && it->second != c.to_just_i64()) {
            it->second = -1;
          }
        }
      }
      if (skip) {
        continue;
      }
      for (const auto& p : dead) {
        box_dead_inputs.insert(defkey + ":" + p);
      }
      for (const auto& [p, v] : consts) {
        if (v >= 0) {
          box_const_outputs.emplace(defkey + ":" + p, v);
        }
      }
    }
  }

  absl::flat_hash_map<std::string, State_box> state_boxes;
  absl::flat_hash_map<std::string, Comb_box> comb_boxes;
  Io_name_map<Val> shared_bbox;
  {
    Io_name_map<int> bw;          // true-blackbox "key:port" -> max real width across designs
    Io_name_map<bool> bsg;        // "key:port" -> signedness of the widest side
    Io_name_map<int64_t> bconst;  // "key:port" -> a proven child's constant output (box_const_outputs)
    auto out_port_name = [](const std::shared_ptr<hhds::GraphIO>& sio, const auto& dp) -> std::string {
      for (const auto& d : sio->get_output_pin_decls()) {
        if (sio->get_output_port_id(d.name) == dp.get_port_id()) {
          return d.name;
        }
      }
      return std::to_string(dp.get_port_id());
    };
    // NAME-SORTED UF input layout for a box def, unioned across all instances
    // on BOTH designs. Per port the width is max(declared bits, DRIVEN real
    // width): a 0-bit (unknown-width) decl must not narrow the slot — the
    // encoder feeds the untruncated driver value, and a 1-bit slot would
    // truncate it to its LSB, letting two genuinely different inputs collide in
    // the UF domain (a false PROVEN with no bbin backstop on the comb path).
    // CONNECTED ports with no IO decl (the encoder's pid-fallback names) are
    // included too — dropping them would model the leaf as independent of a
    // real input.
    auto build_in_ports = [&](const std::vector<Box_inst>& insts_) {
      Io_name_map<int> in_pw;
      for (const auto& bi : insts_) {
        auto sio = bi.node.get_subnode_io();
        absl::flat_hash_map<hhds::Port_id, std::string> in_name;
        for (const auto& d : sio->get_input_pin_decls()) {
          in_name[sio->get_input_port_id(d.name)] = d.name;
          int w = static_cast<int>(d.bits);
          if (auto it = in_pw.find(d.name); it == in_pw.end() || w > it->second) {
            in_pw[d.name] = w;
          }
        }
        // Occurrence_node: hier-resolving pin walk (see make_frame). SORTED so
        // port 0 -- a banked cell's first operand -- keeps its slot, and PLURAL
        // get_driver_pins() so a two-driver carry-in still widens the port by
        // the widest of BOTH drivers, exactly as the per-edge max did. The port
        // name depends only on the sink, so it is resolved once per pin.
        for (auto sink : bi.node.inp_sorted_pins()) {
          auto pid = sink.get_port_id();
          auto nit = in_name.find(pid);
          std::string port = nit != in_name.end() ? nit->second : std::to_string(pid);
          for (auto drv : sink.get_driver_pins()) {
            int w = gu::real_width(drv);
            if (auto it = in_pw.find(port); it == in_pw.end() || w > it->second) {
              in_pw[port] = w;
            }
          }
        }
      }
      std::vector<std::string> pnames;
      pnames.reserve(in_pw.size());
      for (const auto& [n, w] : in_pw) {
        pnames.push_back(n);
      }
      std::sort(pnames.begin(), pnames.end());  // identical layout on both sides
      std::pair<std::vector<std::pair<std::string, int>>, int> out{{}, 0};
      for (const auto& n : pnames) {
        int w = std::max(1, in_pw[n]);
        out.first.emplace_back(n, w);
        out.second += w;
      }
      return out;
    };
    for (const auto& defname : box_defnames) {
      const auto& insts = boxes_by_def[defname];
      const bool collapsed = collapse_ptr != nullptr && collapse_ptr->count(defname) > 0;
      const bool body_resolved = def_has_body.count(defname) > 0;
      if (opts.box_seq && collapsed && body_resolved) {
        // SEQUENCE-TRANSDUCER box (formal.lec.box_model=seq, the default): fall
        // through to the shared-output path below, exactly like a true
        // blackbox. The child's own proof already says "same input sequence
        // from reset => same output sequence", so proving its inputs equal
        // (`bbin:`) and sharing its outputs IS the whole contract. Whether it
        // holds state is invisible from here.
        //
        // Falling through also means the query stays in QF_ABV: no UF, so
        // cvc5's eager bit-blaster remains available.
      } else if (collapsed && body_resolved && !def_stateful[defname]) {
        // STATELESS collapsed leaf -> pairing-free per-def UF box (Comb_box).
        Comb_box box;
        for (const auto& bi : insts) {
          auto sio = bi.node.get_subnode_io();
          for (const auto& e : bi.node.out_edges()) {
            auto dp = e.driver;
            std::string port = out_port_name(sio, dp);
            int w = gu::real_width(dp);
            if (w == 0) {
              w = 1;
            }
            if (auto it = box.out_w.find(port); it == box.out_w.end() || w > it->second) {
              box.out_w[port] = w;
              box.out_sgn[port] = !graph_util::is_unsign(dp);
            }
          }
        }
        std::tie(box.in_ports, box.in_w) = build_in_ports(insts);
        if (box.in_w > 0) {
          cvc5::Sort dom = tm.mkBitVectorSort(static_cast<uint32_t>(box.in_w));
          for (const auto& [port, ow] : box.out_w) {
            box.out_fn[port] = tm.mkConst(tm.mkFunctionSort({dom}, tm.mkBitVectorSort(static_cast<uint32_t>(ow))), "uf_cb:" + defname + ":" + port);
          }
        } else {  // no-input leaf = a constant: one shared symbol per (def, port)
          for (const auto& [port, ow] : box.out_w) {
            box.out_const[port] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(ow)), "cb0:" + defname + ":" + port), ow, box.out_sgn[port]};
          }
        }
        // The encoder looks a Comb_box up by the PER-SIDE callee name; alias
        // every spelling (e.g. slang's flat "entity", Pyrope's "file.entity")
        // onto the same box — the copies share the cvc5 UF terms, so
        // congruence still spans the designs.
        for (const auto& bi : insts) {
          std::string full(bi.node.get_subnode_io()->get_name());
          if (full != defname) {
            comb_boxes[full] = box;
          }
        }
        comb_boxes[defname] = std::move(box);
        continue;
      }
      if (!opts.box_seq && collapsed && body_resolved && def_stateful[defname]) {
        // STATEFUL collapsed leaf -> shared state-aware box per instance pair.
        // Outputs are MOORE — UF_out(state) ONLY, not (inputs, state). A Mealy box
        // (output depends on the current input) adds a combinational input->output
        // path through the leaf; in a pipeline a stage register's q feeds glue that
        // feeds its own d (stall/enable), so q=UF(d,..) -> d -> q is a FALSE
        // combinational cycle that the encoder cannot resolve. Output-from-state-only
        // matches the registered output exactly and stays sound (both designs share
        // UF_out + state; divergent leaf inputs are still caught by the bbin compare
        // points). The next-state transition keeps its (inputs, state) dependence —
        // it feeds the state cut a cycle later, never a combinational loop.
        // Per-DEF io layout, unioned across BOTH designs (max width per port,
        // NAME-SORTED inputs — see build_in_ports) so every instance pair
        // applies the shared UFs to an identically-laid-out concat
        // (State_box::in_ports). Outputs union the decls with the actually
        // driven pins (an undeclared output would otherwise miss its UF and
        // gratuitously fail the encode).
        Io_name_map<int> out_pw;
        for (const auto& bi : insts) {
          auto sio = bi.node.get_subnode_io();
          for (const auto& d : sio->get_output_pin_decls()) {
            int w = std::max(1, static_cast<int>(d.bits));
            if (auto it = out_pw.find(d.name); it == out_pw.end() || w > it->second) {
              out_pw[d.name] = w;
            }
          }
          for (const auto& e : bi.node.out_edges()) {
            auto dp = e.driver;
            std::string port = out_port_name(sio, dp);
            int w = std::max(1, gu::real_width(dp));
            if (auto it = out_pw.find(port); it == out_pw.end() || w > it->second) {
              out_pw[port] = w;
            }
          }
        }
        auto [in_ports, in_w] = build_in_ports(insts);
        for (const auto& bi : insts) {
          const std::string& bk = (bi.in_ref ? ref_box_keys : impl_box_keys).at(bi.nk);
          if (state_boxes.count(bk)) {
            continue;  // the other design's corresponding instance built it (shared UFs)
          }
          State_box box;
          box.in_ports = in_ports;
          box.in_w = in_w;
          box.state_w = 64;  // abstract state width (the same for both designs -> sound)
          cvc5::Sort bv_state = tm.mkBitVectorSort(static_cast<uint32_t>(box.state_w));
          for (const auto& [pname, ow] : out_pw) {
            box.out_w[pname] = ow;
            box.out_fn[pname] = tm.mkConst(tm.mkFunctionSort({bv_state}, tm.mkBitVectorSort(static_cast<uint32_t>(ow))), "uf_out:" + bk + ":" + pname);
          }
          std::vector<cvc5::Sort> next_dom;  // next_state = UF_next(inputs, state)
          if (box.in_w > 0) {
            next_dom.push_back(tm.mkBitVectorSort(static_cast<uint32_t>(box.in_w)));
          }
          next_dom.push_back(bv_state);
          box.next_fn = tm.mkConst(tm.mkFunctionSort(next_dom, bv_state), "uf_next:" + bk);
          state_boxes[bk] = std::move(box);
        }
        continue;
      }
      // TRUE blackbox (unresolved def, or a collapse def with no body): shared
      // output symbols per correspondence key, at the max width across designs.
      for (const auto& bi : insts) {
        const std::string& bk = (bi.in_ref ? ref_box_keys : impl_box_keys).at(bi.nk);
        auto sio = bi.node.get_subnode_io();
        for (const auto& e : bi.node.out_edges()) {
          auto dp = e.driver;
          std::string port = out_port_name(sio, dp);
          std::string key = bk + ":" + port;
          int w = gu::real_width(dp);
          if (w == 0) {
            w = 1;
          }
          if (auto it = bw.find(key); it == bw.end() || w > it->second) {
            bw[key] = w;
            bsg[key] = !graph_util::is_unsign(dp);
          }
          if (auto cit = box_const_outputs.find(defname + ":" + port); cit != box_const_outputs.end()) {
            bconst[key] = cit->second;
          }
        }
      }
    }
    for (const auto& [key, w] : bw) {
      // A proven child's constant output (box_const_outputs) is that constant
      // on both sides; it must fit the shared width, else stay a free symbol.
      if (auto cit = bconst.find(key); cit != bconst.end() && (w >= 63 || cit->second < (int64_t{1} << w))) {
        shared_bbox[key] = Val{tm.mkBitVector(static_cast<uint32_t>(w), static_cast<uint64_t>(cit->second)), w, bsg[key]};
        continue;
      }
      shared_bbox[key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(w)), "bb:" + key), w, bsg[key]};
    }
  }
  // ── Memory correspondence ─────────────────────────────────────────────────
  // ONE hierarchical walk per design (the encoder's scope, collapsed leaves
  // opaque) keys every Memory cut by its structural node key. The key is
  // "<shape>:n:<correspondence name>" when the memory has a real name (not the
  // hhds "n<id>" fallback, which says nothing about correspondence) that occurs
  // exactly ONCE in the shape bucket on EACH side (name-first pairing: a
  // Verilog array name and a Pyrope memory name both survive their front-ends,
  // and cgen's wrapper storage decodes back to it --
  // memory_correspondence_name), else "<shape>#<ordinal>" over the
  // unnamed/unmatched remainder in walk order (the legacy occurrence pairing,
  // now only for the memories a name cannot pair).
  // Pairing by occurrence ALONE crossed two same-shape memories whenever the
  // front-ends listed them in different orders (cgen emits a reset-valued
  // memory inline, ahead of the wrapper-instance ones): a false REFUTE when
  // shape_collapse_ok caught it, and a verdict under that crossed (renamed)
  // correspondence when it did not, unlike the name pairing flops get. Every
  // site that keys a memory reads these maps, and so does the encoder
  // (set_mem_keys).
  struct Mem_census_entry {
    std::string nk;     // box_node_key: the structural node identity
    std::string shape;  // "<size>x<bits>"
    std::string name;   // hier name
    bool named;         // the node carries its own name
    bool uninit;        // a port-written memory with no initial contents, reset arm or $readmem image
    int origin;         // what defines the contents: bit 0 = an initial value, bit 1 = a reset arm, bit 2 = whole-array writes
    Mem_sig sig;
  };
  auto mem_census = [&](hhds::Graph* g) {
    std::vector<Mem_census_entry> out;
    for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
        continue;
      }
      auto sig = read_mem_sig(node);
      const auto mtype = graph_util::get_driver_of_sink_name(node, "type");
      int origin = 0;
      for (int bit = 0; const char* pin : {"initial", "reset", "update"}) {
        origin |= graph_util::get_driver_of_sink_name(node, pin).is_invalid() ? 0 : 1 << bit;
        ++bit;
      }
      const bool uninit
          = sig.n_wr > 0 && !(mtype.is_const() && graph_util::const_of(mtype).to_just_i64() == 2) && origin == 0 && !graph_util::memory_image_of(node);
      out.push_back(Mem_census_entry{.nk = box_node_key(node),
                                     .shape = std::to_string(sig.size) + "x" + std::to_string(sig.bits),
                                     .name = std::string(node.get_hier_name()),
                                     .named = !node.get_name().empty(),
                                     .uninit = uninit,
                                     .origin = origin,
                                     .sig = sig});
    }
    return out;
  };
  const auto ref_mem_census = mem_census(ref);
  const auto impl_mem_census = mem_census(impl);
  Io_name_map<std::string> ref_mem_cut_keys, impl_mem_cut_keys;
  absl::flat_hash_set<std::string> positional_mem_keys;  // keys paired by memory_index_path, not by name
  {
    // "<shape>\x1f<correspondence name>" -> count of the NAMED memories: an
    // unnamed node whose hhds fallback spells the same text must not unpair
    // (or pair) a real name on the other side.
    Io_name_map<int> ref_cnt, impl_cnt;
    for (const auto* census : {&ref_mem_census, &impl_mem_census}) {
      auto& cnt = census == &ref_mem_census ? ref_cnt : impl_cnt;
      for (const auto& e : *census) {
        if (e.named) {
          ++cnt[e.shape + "\x1f" + memory_correspondence_name(e.name)];
        }
      }
    }
    auto name_paired = [&](const Mem_census_entry& e, const std::string& cname) {
      const auto ck = e.shape + "\x1f" + cname;
      return e.named && !cname.empty() && ref_cnt[ck] == 1 && impl_cnt[ck] == 1;
    };
    // POSITIONAL pairing for the uninitialized memories a name cannot pair
    // (memory_index_path): a Pyrope loop and a Verilog generate that build the
    // same grid agree on leaf + iteration indices although no path segment
    // matches. Only a "<shape>\x1f<leaf@indices>" that is unique on BOTH sides
    // pairs. It is weaker evidence than a name, so it is restricted to
    // port-written memories with no initial contents on either side (any
    // bijection of free initial contents is a valid choice for an X
    // reference, and these are the memories whose unknown entries BMC
    // tracks), BMC keeps the
    // reference's unwritten entries unknown (positional_mem_keys, below), and
    // induction only uses it as a hypothesis it must re-establish every step.
    // Under formal.lec.gold_x=zero an uninitialized reference reads zeros, so
    // there is no free choice to make and no positional pair.
    Io_name_map<int> ref_pos_cnt, impl_pos_cnt;
    for (const auto* census : {&ref_mem_census, &impl_mem_census}) {
      auto& cnt = census == &ref_mem_census ? ref_pos_cnt : impl_pos_cnt;
      for (const auto& e : *census) {
        if (e.uninit && !name_paired(e, memory_correspondence_name(e.name))) {
          ++cnt[e.shape + "\x1f" + memory_index_path(e.name)];
        }
      }
    }
    Io_name_map<std::array<std::vector<const Mem_census_entry*>, 2>> rest;  // per shape and side, in walk order
    for (const auto* census : {&ref_mem_census, &impl_mem_census}) {
      auto& keys = census == &ref_mem_census ? ref_mem_cut_keys : impl_mem_cut_keys;
      for (const auto& e : *census) {
        const auto cname = memory_correspondence_name(e.name);
        if (name_paired(e, cname)) {
          keys[e.nk] = mem_state_key(e.sig, cname);
          continue;
        }
        if (e.uninit && opts.gold_x != "zero") {
          const auto ipath = memory_index_path(e.name);
          const auto pk = e.shape + "\x1f" + ipath;
          if (ref_pos_cnt[pk] == 1 && impl_pos_cnt[pk] == 1) {
            keys[e.nk] = mem_state_key(e.sig, "pos:" + ipath);  // '@' never appears in a correspondence name
            positional_mem_keys.insert(keys[e.nk]);
            continue;
          }
        }
        rest[e.shape][census == &ref_mem_census ? 0 : 1].push_back(&e);
      }
    }
    // The others pair by their order in the shape. Contents and resets come first: an array that has them is not the
    // counterpart of one that has none, unless the two designs differ in how many there are.
    for (auto& [shape, sides] : rest) {
      const auto kinds_of = [](const auto& side, int mask) {
        std::array<int, 8> count{};
        for (const auto* e : side) {
          ++count[static_cast<size_t>(e->origin & mask)];
        }
        return count;
      };
      int mask = 7;
      for (; mask != 0 && kinds_of(sides[0], mask) != kinds_of(sides[1], mask); mask = mask == 7 ? 1 : 0) {
      }
      for (size_t side = 0; side < 2; ++side) {
        std::ranges::stable_sort(sides[side], {}, [&](const auto* e) { return e->origin & mask; });
        for (int ordinal = 0; const auto* e : sides[side]) {
          (side == 0 ? ref_mem_cut_keys : impl_mem_cut_keys)[e->nk] = mem_state_key(e->sig, ordinal++);
        }
      }
    }
  }
  // The cross-design key of a Memory cut of `g` (a design this query compares).
  // Every site walks the same scope with the same predicate, so a miss means the
  // walks drifted: the memory then gets a private key, which shares nothing
  // (sound; at worst an uninitialized read refutes).
  auto mem_cut_key = [&](const hhds::Graph* g, const hhds::Occurrence_node& node) -> std::string {
    const auto nk = box_node_key(node);
    const auto& map = g == ref ? ref_mem_cut_keys : impl_mem_cut_keys;
    if (auto it = map.find(nk); it != map.end()) {
      return it->second;
    }
    return std::string(g == ref ? "\x01m:ref:" : "\x01m:impl:") + nk;
  };

  // formal.ignore_memory: a BLACKBOXED memory's read douts ride the same shared
  // channel as a true blackbox's outputs — one symbol per (memory, read port),
  // re-minted per cycle by step_bbox and given to BOTH encoders. Building them
  // here rather than letting each encoder mint its own is not a nicety: cvc5's
  // mkConst does NOT intern by name, so two same-named constants are DISTINCT
  // variables, and the reads would be free on each side independently — the
  // classic per-side free-constant counterexample (`q(ref=254 impl=255)`), a
  // false REFUTE on an equivalent pair. Measured exactly that before this.
  if (!opts.ignore_memory.empty()) {
    // Walk BOTH designs: the key is the cross-design memory key, so the two
    // agree by construction, and a memory ignored on one side must be ignored
    // on the other or the shared symbol is one-sided.
    for (auto* g : {ref, impl}) {
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges() || !memory_is_ignored(node, opts.ignore_memory)) {
          continue;
        }
        auto sig = read_mem_sig(node);
        std::string key = mem_cut_key(g, node);
        for (int r = 0; r < sig.n_rd; ++r) {
          const std::string k = "ignmem:" + key + ":rd" + std::to_string(r);
          if (shared_bbox.find(k) == shared_bbox.end()) {
            shared_bbox[k] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(sig.bits)), "bb:" + k), sig.bits, false};
          }
        }
      }
    }
  }
  const auto* state_boxes_ptr = state_boxes.empty() ? nullptr : &state_boxes;
  const auto* comb_boxes_ptr = comb_boxes.empty() ? nullptr : &comb_boxes;

  // A stateful or stateless collapse adds uninterpreted functions; widen the
  // logic to include UF (and keep arrays for the memory cut). The eager internal
  // bit-blaster has no UF/array theory, so a UF query keeps the default solver
  // (below).
  //
  // formal.int_blast: cvc5's solve-bv-as-int preprocessing translates the whole
  // BV encoding to unbounded-integer arithmetic (VMCAI'22 int-blasting; bitwise
  // ops become lazily-refined `iand`). The translation is equisatisfiable, so
  // verdicts stay sound, but the resulting problem is nonlinear integer
  // arithmetic — the logic must widen past QF_ABV, and the eager bit-blaster
  // (below) is moot because no BV terms survive preprocessing.
  // "auto" (the default) means BV here: the int-blasted leg is the DRIVER-level
  // int_blast_retry, which re-enters with an explicit "iand".
  const bool int_blast = opts.int_blast != "off" && opts.int_blast != "auto" && !opts.int_blast.empty();
  if (int_blast) {
    if (opts._int_blast_auto) {
      solver.set_term_limit(size_t{1} << 15U);  // a sum of 1024 distributed products has 24k terms and is proven in 79 s
    }
    solver.setLogic("QF_AUFBVNIA");
    solver.setOption("solve-bv-as-int", opts.int_blast);
  } else {
    solver.setLogic(state_boxes_ptr != nullptr || comb_boxes_ptr != nullptr ? "QF_AUFBV" : "QF_ABV");  // BV + arrays (+UF)
  }

  // cvc5 1.3.4's full array propagation recursively preregisters fresh
  // select(store(...), i) terms. Wide hardware arrays can exhaust a worker's
  // stack (RenameBuffer: propagateRowLemma -> preRegisterTermInternal).
  // Propagate existing reads only; lazy array lemmas retain the same theory.
  solver.setOption("arrays-prop", "1");
  // The BMC reference's memory knowledge plane starts as a constant array.

  // Per-checkSat wall-clock bound (formal.work_budget seconds; 0 = unbounded). Hard
  // nonlinear miters (a chain of two multiplies — associativity, distributivity,
  // 3-way commutativity at >=16 bits) make cvc5's bit-blast never return. Without
  // this, `lhd lec` freezes forever. A bound makes the timed-out checkSat come
  // back `unknown`, which both checkSat sites already map to Verdict::Undecided — a
  // SOUND degrade (never a false Proven/Refuted). tlimit-per resets per query, so
  // it bounds each decisive checkSat in the comb / inductive / BMC frames.
  if (opts.work_budget > 0) {
    solver.setOption("reproducible-resource-limit", rlimit_of_ticks(static_cast<long long>(opts.work_budget) * 1000));
  }
  // Deterministic per-query budget: a machine-independent resource
  // counter, so a verdict is reproducible across build modes / machines. Resets
  // per checkSat, like tlimit-per, and a resource-out returns `unknown` (the same
  // SOUND degrade). The compile tier sets this with timeout=0; both may be set.
  if (opts.compile_resource_limit > 0) {
    solver.setOption("reproducible-resource-limit", std::to_string(opts.compile_resource_limit));
  }

  // ── One shared solver allowance for this query ──────────────────────────────
  // `formal.work_budget` covers formal solving only. Parsing, graph transforms, and
  // construction of the CVC5 representation are deliberately outside it. Each
  // checkSat is capped by the allowance left after earlier solver calls.
  //
  // SOUND: shrinking a bound only ever turns a checkSat into `unknown` (-> Unknown),
  // never a false Proven/Refuted — the same degrade the fixed tlimit-per already had.
  // The 1s floor mirrors the hier scheduler: a straggler still earns a real attempt
  // instead of a 0 that would read as UNBOUNDED to cvc5.
  // OFF (byte-identical to the old per-phase behavior) for the deterministic
  // rlimit/compile tier and for timeout==0 (unbounded), so CI stays reproducible.
  const bool budget_on = opts.work_budget > 0 && opts.compile_resource_limit == 0;
  const long long budget_ms = static_cast<long long>(opts.work_budget) * 1000;
  // the per-unit min_work: the floor this query never drops below once the shared
  // allowance is spent (>=1ms — 0 reads as UNBOUNDED to cvc5).
  const long long budget_floor_ms = std::max<long long>(1, static_cast<long long>(opts.min_work) * 1000);
  livehd::work_clock::duration solve_spent{};
  auto budget_left_ms = [&]() -> long long {
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(solve_spent).count();
    return std::max<long long>(budget_floor_ms, budget_ms - spent);
  };
  // An ABC batch settles cones one by one and has nothing to show for one it does not start, so it may use all that is left of this
  // query's allowance (0 = there is none). It must not use more: one definition would spend what the others were given.
  auto batch_budget_left = [&]() -> int64_t {
    if (opts._work_end != livehd::work_clock::time_point{}) {
      return std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(opts._work_end - livehd::work_clock::now()).count());
    }
    return budget_on ? std::max<int64_t>(1, budget_left_ms()) : 0;
  };
  // Run one solver query against the remaining allowance and accumulate only
  // time spent inside cvc5. The counter includes every check even when the wall
  // budget is disabled so lhd.stats remains accurate.
  //
  // INVARIANT (verified by grep, and the reason the counter lives here): every
  // solver.checkSat() in this function goes through solve_check. cvc5 exposes NO checkSat
  // counter under bv-solver=bitblast-internal (the whole
  // theory::bv::BVSolverBitblast::cadical::* family is absent), so LiveHD counts
  // them itself here. Adding a raw checkSat both bypasses the shared budget and
  // makes `--stats` undercount.
  //
  // The increment is deliberately OUTSIDE the `if (budget_on)` body: budget_on is
  // false whenever formal.work_budget=0 or the compiler-private resource cap is active, so counting inside would
  // report 0 checks on the common configurations.
  auto solve_check = [&]() -> cvc5::Result {
    if (acc != nullptr) {
      ++acc->checks;
    }
    if (budget_on) {
      solver.setOption("reproducible-resource-limit", rlimit_of_ticks(budget_left_ms()));
    }
    const auto t0 = livehd::work_clock::now();
    auto r = solver.checkSat();
    solve_spent += livehd::work_clock::now() - t0;
    res.solve_work = std::chrono::duration_cast<std::chrono::milliseconds>(solve_spent).count();
    return r;
  };

  // Bit-blasting BV sub-solver. cvc5's default LAZY bitblast solver can return a
  // spurious SAT on these wide multi-output arithmetic miters: it reports SAT
  // while the underlying CaDiCaL is actually UNSAT, so the miter false-REFUTEs
  // and a witness query (getValue) then aborts inside CaDiCaL ("can only get
  // value in satisfied state"). The EAGER internal bit-blaster solves the same
  // miters correctly and keeps the SAT assignment, so witness extraction is
  // safe — but it has no theory of arrays, so restrict it to array-free queries.
  // Memory cuts (M4) introduce array symbols; those keep the default solver.
  bool has_mem = false;
  const auto blast_bits = solver_profile(opts.profile).pure_bv_only ? kEager_array_blast_index_bits : kArray_blast_index_bits;
  bool has_small_mem = false;
  for (auto* g : {ref, impl}) {
    // Hierarchical: a memory one level down still introduces ARRAY symbols, and
    // the eager bit-blaster this gates has no array theory.
    for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) == Ntype_op::Memory) {
        has_mem = true;
        if (const auto sig = read_mem_sig(node); sig.bits > 0 && sig.size > 0 && sig.addr_w > 0 && static_cast<uint32_t>(sig.addr_w) <= blast_bits) {
          has_small_mem = true;
          break;
        }
      }
    }
    if (has_small_mem) {
      break;
    }
  }
  // Memories of at most 2^blast_bits entries reach cvc5 as
  // per-entry bit-vectors, not arrays (array_blast.hpp): the lazy array solver
  // case-splits on every pair of symbolic addresses across the unrolling,
  // which made a two-lane 4x8 design under the reference's unknown-state
  // tracking take 21 s at BMC bound 2 and time out at bound 3. When no larger
  // array remains, the query is solved as QF_BV.
  if (has_small_mem) {
    solver.set_array_blast(blast_bits);
  }
  solver.set_profile(opts.profile, {.has_mem = has_mem,
                                    .has_boxes = state_boxes_ptr != nullptr || comb_boxes_ptr != nullptr,
                                    .witness = opts.witness || is_sampled(opts.effort),
                                    .compiler_budget = opts.compile_resource_limit > 0,
                                    .int_blast = int_blast});
  if (!has_mem && state_boxes_ptr == nullptr && comb_boxes_ptr == nullptr && !int_blast) {
    solver.setLogic("QF_BV");
  }
  if (opts.witness || is_sampled(opts.effort)) {
    solver.setOption("produce-models", "true");
  }

  // ── diverged-use memory collapse guard ───────────────────────────
  // Memories collapse by SHAPE (size×bits) × the correspondence key built above:
  // name-first, occurrence order for the remainder. A NAME pair is the tier-1
  // name pairing (lec's correspondence basis). An OCCURRENCE pair is a
  // soundness hazard ONLY when a shape bucket holds MORE
  // THAN ONE memory per side and the two front-ends correspond them in a
  // different order than declaration: the wrong two memories then share one
  // current-state array, which can mask a real difference (false PROVEN) or
  // invent one (false REFUTE). We only ACT on that hazard when semdiff has a
  // confident structural opinion about the bucket's memories (opts.mem_match,
  // its full-match mem pairs): if semdiff paired any memory of an ambiguous
  // bucket, the key pairing must agree with semdiff at every pair, else the
  // bucket is left UNCOLLAPSED (skip minting the shared symbol ⇒ the encoder
  // falls back to fresh per-design arrays — sound, worst case Unknown). When
  // semdiff has NO opinion (the common case, incl. every self-LEC and
  // single-memory-per-shape design) the collapse is UNCHANGED from before this
  // guard — so it can never regress an existing verdict, only remove a
  // semdiff-contradicted (diverged) collapse.
  //
  // Per shape: every memory's hier name in walk order (the census the encoder
  // enumerates), and the (ref, impl) name pairs that share a key.
  // Same hierarchy rule as build_shared_mems: a census that stops at the top
  // body reports 0 memories for a shape that exists one level down, and
  // shape_collapse_ok's `rn <= 1 && in <= 1` fast path then declares that
  // shape UNAMBIGUOUS from an EMPTY census -- silently disabling the
  // crossed-occurrence guard it exists to enforce.
  auto mem_names_by_shape = [](const std::vector<Mem_census_entry>& census) {
    absl::flat_hash_map<std::string, std::vector<std::string>> by;
    for (const auto& e : census) {
      if (e.sig.bits > 0 && e.sig.size > 0) {
        by[e.shape].push_back(e.name);
      }
    }
    return by;
  };
  const auto ref_mem_shapes = mem_names_by_shape(ref_mem_census);
  const auto impl_mem_shapes = mem_names_by_shape(impl_mem_census);
  absl::flat_hash_map<std::string, std::vector<std::pair<std::string, std::string>>> mem_pairs_by_shape;
  absl::flat_hash_set<std::string> positional_pairs;  // ref name \x01 impl name, paired by memory_index_path
  {
    Io_name_map<std::string> impl_name_of_key;
    for (const auto& e : impl_mem_census) {
      impl_name_of_key.emplace(impl_mem_cut_keys.at(e.nk), e.name);
    }
    for (const auto& e : ref_mem_census) {
      if (e.sig.bits <= 0 || e.sig.size <= 0) {
        continue;
      }
      if (auto it = impl_name_of_key.find(ref_mem_cut_keys.at(e.nk)); it != impl_name_of_key.end()) {
        mem_pairs_by_shape[e.shape].emplace_back(e.name, it->second);
        if (positional_mem_keys.contains(ref_mem_cut_keys.at(e.nk))) {
          positional_pairs.insert(e.name + "\x01" + it->second);
        }
      }
    }
  }
  if (livehd::debug::env<"LHD_LEC_DUMP_MEMS">() != nullptr) {
    auto dump = [](const std::vector<Mem_census_entry>& census, const Io_name_map<std::string>& keys, const char* side) {
      for (const auto& e : census) {
        std::fprintf(stderr, "[LEC_MEM %s] %s %s => %s%s key=%s\n", side, e.shape.c_str(), e.name.c_str(), memory_correspondence_name(e.name).c_str(),
                     is_cgen_memory_storage_name(e.name) ? " [cgen]" : "", display_name(keys.at(e.nk)).c_str());
      }
    };
    dump(ref_mem_census, ref_mem_cut_keys, "REF");
    dump(impl_mem_census, impl_mem_cut_keys, "IMPL");
  }
  absl::flat_hash_set<std::string> mem_confirmed;  // canon(ref)\x01canon(impl) confident semdiff mem pairs
  absl::flat_hash_set<std::string> mem_opined;     // canon name of any memory semdiff paired (either side)
  for (const auto& [rn, in] : opts.mem_match) {
    mem_confirmed.insert(canon_flop_name(rn) + "\x01" + canon_flop_name(in));
    mem_opined.insert(canon_flop_name(rn));
    mem_opined.insert(canon_flop_name(in));
  }
  absl::flat_hash_set<std::string> mem_diverged;  // canon names semdiff flagged as genuinely diverged
  for (const auto& n : opts.mem_diverged) {
    mem_diverged.insert(canon_flop_name(n));
  }
  auto bucket_has_diverged = [&](const std::vector<std::string>& names) {
    for (const auto& n : names) {
      if (mem_diverged.count(canon_flop_name(n))) {
        return true;
      }
    }
    return false;
  };
  // true ⇒ this shape's key pairing is trustworthy, so collapse it.
  auto shape_collapse_ok = [&](const std::string& sg) -> bool {
    auto ri = ref_mem_shapes.find(sg);
    auto ii = impl_mem_shapes.find(sg);
    size_t rn = ri == ref_mem_shapes.end() ? 0 : ri->second.size();
    size_t in = ii == impl_mem_shapes.end() ? 0 : ii->second.size();
    // At most one memory of this shape per side: the pairing is UNAMBIGUOUS
    // (only one candidate each side, or one side + a wide-flop bridge), so it
    // is always safe to collapse — the crossed-pairing hazard the guard exists
    // for needs >1 memory per side. This MUST precede the diverged check
    // below: semdiff cannot structurally pair positional-named memories that are
    // equivalent but differently shaped internally (fwd on/off, a wide-flop
    // counterpart, differently-ordered reads), so it flags them "no full match"
    // ⇒ mem_diverged. Treating that as a real divergence here would refuse the
    // shared INITIAL-CONTENTS symbol and false-REFUTE every uninitialized read
    // (mem_const_idx / mem_rtl_rf / mem_whole_cond_const) even though the pairing
    // is forced. A genuine init/kind difference still refutes on the compared
    // outputs (the encoder builds each side's next-state per design).
    if (rn <= 1 && in <= 1) {
      return true;
    }
    const std::vector<std::pair<std::string, std::string>> no_pairs;
    const auto pit = mem_pairs_by_shape.find(sg);
    const auto& pairs = pit == mem_pairs_by_shape.end() ? no_pairs : pit->second;
    // Name-anchored check: when every pair carries the SAME canonical name on
    // both sides, the key pairing IS the tier-1 name pairing, so it is
    // trustworthy regardless of extra memories on the longer side — their keys
    // are never generated by the other side, so their 'shared' symbol is
    // minted but never shared (a free per-design array, sound). This is the
    // flatten-asymmetry case: slang (9d8ff5a92) lowers a runtime-indexed COMB
    // array to packed shift/mask logic, so the impl loses a memory the Pyrope
    // ref keeps (bucket {q,d} vs {q}), semdiff flags the survivor-less `d` "no
    // counterpart", and refusing the WHOLE bucket would strip `q` of its shared
    // initial-contents symbol and false-REFUTE every uninitialized read
    // (prp-v2prp2v-comb_array_const_index_read). A diverged memory in a pair
    // still falls through to the refusal below.
    {
      bool aligned = !pairs.empty();
      for (size_t i = 0; i < pairs.size() && aligned; ++i) {
        const auto& [rname, iname] = pairs[i];
        if (positional_pairs.contains(rname + "\x01" + iname)) {
          // A positional pair (uninitialized on both sides, see the census) is
          // a correspondence CHOICE, not a claim semdiff could refute: the
          // reference's unwritten entries stay unknown in BMC, and induction
          // re-proves the pairing every step. Only a confident semdiff pair
          // that puts either memory with a DIFFERENT partner overrules it. A
          // semdiff "no counterpart" is no evidence here: semdiff may not see
          // the other side's memory at all (e.g. one inside a compact loop).
          const auto rc = canon_flop_name(rname);
          const auto ic = canon_flop_name(iname);
          aligned = mem_confirmed.contains(rc + "\x01" + ic) || (!mem_opined.contains(rc) && !mem_opined.contains(ic));
          continue;
        }
        const std::string rcn = memory_correspondence_name(rname);
        const std::string icn = memory_correspondence_name(iname);
        const bool cgen_exact = is_cgen_memory_storage_name(rname) != is_cgen_memory_storage_name(iname);
        aligned = !rcn.empty() && rcn == icn && (cgen_exact || mem_diverged.count(rcn) == 0);
      }
      if (aligned) {
        return true;
      }
    }
    // A GENUINELY diverged memory (semdiff kind/init mismatch or no counterpart)
    // in an AMBIGUOUS (>1 per side) shape must never be force-collapsed — the
    // sides use/init it differently, so one shared current-state array would be
    // unsound. Uncollapse the whole shape (the diverged-use case this guard exists
    // for; "Rarely" per the todo, so the completeness cost of dropping the bucket
    // is negligible).
    if ((ri != ref_mem_shapes.end() && bucket_has_diverged(ri->second)) || (ii != impl_mem_shapes.end() && bucket_has_diverged(ii->second))) {
      return false;
    }
    // Only second-guess an ambiguous bucket when semdiff actually paired one of
    // its memories; otherwise preserve the pre-guard collapse (so this guard
    // never regresses a design semdiff said nothing about — e.g. self-LEC).
    bool opined = false;
    for (size_t i = 0; i < rn && !opined; ++i) {
      opined = mem_opined.count(canon_flop_name(ri->second[i])) != 0;
    }
    for (size_t i = 0; i < in && !opined; ++i) {
      opined = mem_opined.count(canon_flop_name(ii->second[i])) != 0;
    }
    if (!opined) {
      return true;  // no semdiff signal for this bucket: unchanged collapse
    }
    if (rn != in || pairs.size() != rn) {
      return false;  // semdiff opined + a count mismatch ⇒ correspondence diverges
    }
    for (const auto& [rname, iname] : pairs) {
      if (mem_confirmed.count(canon_flop_name(rname) + "\x01" + canon_flop_name(iname))) {
        continue;  // semdiff confirms this pair
      }
      return false;  // semdiff contradicts (diverged): keep the whole bucket uncollapsed
    }
    return true;
  };

  // Shared current-state ARRAY symbol per memory cut key, across both designs
  // (the "collapse corresponding memories" assumption). Built once; the encoder
  // reuses the symbol for the matching memory in each design.
  auto build_shared_mems = [&](std::string_view tag) {
    Io_name_map<cvc5::Term> sm;
    auto add = [&](hhds::Graph* g) {
      // HIERARCHICAL, like the flop census (add_flops): the ENCODER enumerates
      // memories with forward_hier under the ambient opaque scope, so a census
      // that walked only the top BODY missed every memory one level down. Those
      // got no shared current-state array -- each design minted its own free
      // array -- and the miter REFUTED two BYTE-IDENTICAL designs. Measured with
      // formal.lec.hier=false (the config that puts a submodule memory in the
      // top miter); see lhd/tests/mem_hier_census_test.sh.
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
          continue;
        }
        Mem_sig sig = read_mem_sig(node);
        if (sig.bits <= 0 || sig.size <= 0) {
          continue;
        }
        std::string sg = std::to_string(sig.size) + "x" + std::to_string(sig.bits);
        if (!shape_collapse_ok(sg)) {
          // A one-sided Memory bucket is not a correspondence claim at all:
          // give each source Memory its own array so the exact name-directed
          // Memory<->ABC-flop-bank bridge below can relate it to the mapped
          // storage cells.  This is still conservative when no complete bank
          // exists -- the array remains private to that side and an observable
          // uninitialized read can only refute.  Suppress only the genuinely
          // ambiguous case where BOTH designs still contain memories of this
          // shape; minting the same key there would assert the very pairing
          // that shape_collapse_ok rejected.
          const auto rit = ref_mem_shapes.find(sg);
          const auto iit = impl_mem_shapes.find(sg);
          const bool ref_has = rit != ref_mem_shapes.end() && !rit->second.empty();
          const bool impl_has = iit != impl_mem_shapes.end() && !iit->second.empty();
          if (ref_has && impl_has) {
            continue;
          }
        }
        std::string key = mem_cut_key(g, node);
        if (sm.count(key)) {
          continue;
        }
        cvc5::Sort asort = tm.mkArraySort(tm.mkBitVectorSort(static_cast<uint32_t>(sig.addr_w)), tm.mkBitVectorSort(static_cast<uint32_t>(sig.bits)));
        sm[key] = tm.mkConst(asort, std::string(tag) + key);
      }
    };
    add(ref);
    add(impl);
    return sm;
  };

  // A memory's constant power-on contents (its `initial` pin), keyed by its cut
  // key, as a size*bits binary string (entry 0 in the low bits, unknown bits spelled `?`).
  // A `$readmem` image is a startup command, not a constant, and is skipped.
  // `writable_only` keeps only the memories whose current contents the encoder
  // takes from the SHARED persistent array (encode.cpp is_comb / is_rom): a
  // type==2 array is rebuilt from its own init/update each cycle, and a ROM
  // (no write port, no whole-array `update` bus) is pinned to its own init. A
  // memory written only through `update` has n_wr == 0 but is NOT a ROM.
  auto collect_memory_inits = [&](hhds::Graph* g, bool writable_only = false) {
    Io_name_map<std::string> out;
    for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
        continue;
      }
      Mem_sig sig = read_mem_sig(node);
      if (sig.bits <= 0 || sig.size <= 0) {
        continue;
      }
      if (writable_only) {
        auto tpin = graph_util::get_driver_of_sink_name(node, "type");
        if (tpin.is_const() && graph_util::const_of(tpin).to_just_i64() == 2) {
          continue;  // comb array: per-design contents every cycle
        }
        if (sig.n_wr <= 0 && graph_util::get_driver_of_sink_name(node, "update").is_invalid()) {
          continue;  // ROM: per-design a_cur pinned to its own init
        }
      }
      std::string key = mem_cut_key(g, node);
      auto init = graph_util::get_driver_of_sink_name(node, "initial");
      if (init.is_invalid() || !init.is_const() || graph_util::memory_image_of(node)) {
        continue;
      }

      const int width = sig.size * sig.bits;
      std::string bin = graph_util::const_of(init).to_binary();
      for (auto& ch : bin) {
        if (ch != '0' && ch != '1') {
          ch = '?';
        }
      }
      if (static_cast<int>(bin.size()) < width) {
        bin.insert(bin.begin(), static_cast<size_t>(width - bin.size()), bin.front() == '?' ? '?' : '0');
      } else if (static_cast<int>(bin.size()) > width) {
        bin.erase(0, bin.size() - static_cast<size_t>(width));
      }
      out[key] = std::move(bin);
    }
    return out;
  };

  // The cut keys of `g`'s `$readmem` image memories, ROMs included. An image
  // is externally loaded power-on state: DEFINED contents (not X) that are
  // never compared file to file, so two images share one array -- and a
  // reference image pairs ONLY with an implementation image. An implementation
  // memory without one (uninitialized, initialized or reset) does not load the
  // reference's contents: initialized reference vs uninitialized
  // implementation refutes (owner ruling 2026-10-16), and a constant is never
  // accepted for an image (lhd/tests/readmem_smoke.sh). Both engines used to
  // treat a written reference image as an X memory and proved it against a
  // constant-initialized or uninitialized implementation (lec_mem_image_test).
  auto collect_memory_images = [&](hhds::Graph* g) {
    absl::flat_hash_set<std::string> out;
    for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) == Ntype_op::Memory && node.has_out_edges() && graph_util::memory_image_of(node)) {
        out.insert(mem_cut_key(g, node));
      }
    }
    return out;
  };
  // The reference image keys an implementation memory WITHOUT an image shares.
  auto ref_images_without_impl_image = [&]() {
    const auto ref_images = collect_memory_images(ref);
    const auto impl_images = collect_memory_images(impl);
    absl::flat_hash_set<std::string> impl_keys;
    for (auto node : impl->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) == Ntype_op::Memory && node.has_out_edges()) {
        impl_keys.insert(mem_cut_key(impl, node));
      }
    }
    std::set<std::string> out;  // ordered: the induction refusal lists them
    for (const auto& key : ref_images) {
      if (impl_keys.contains(key) && !impl_images.contains(key)) {
        out.insert(key);
      }
    }
    return out;
  };

  // ── Tuple-leaf <-> flat-bus port correspondence (both engines) ────────────
  // See detect_port_bundles above. INPUTS: one shared flat symbol per base;
  // the flat side's decl consumes it whole, each leaf decl consumes
  // extract(symbol, hi, lo) per the first-leaf-is-MSB layout — both sides are
  // then constrained to the IDENTICAL input space (no extra freedom, no lost
  // bits). OUTPUTS: one synthesized compare point per bundle,
  // concat(leaves in decl order) == flat value, counted as MATCHED in the
  // completeness bookkeeping. Flop/next-state pairing is untouched (it is
  // keyed by canon_flop_name, not port names).
  const std::vector<Port_bundle> port_bundles = detect_port_bundles(ref, impl);
  std::vector<const Port_bundle*> in_bundles, out_bundles;
  for (const auto& b : port_bundles) {
    (b.is_input ? in_bundles : out_bundles).push_back(&b);
  }
  std::string bundle_note;
  if (!port_bundles.empty()) {
    bundle_note = "; leaf<->bus port bundle(s):";
    for (const auto& b : port_bundles) {
      bundle_note += " " + b.base + (b.is_input ? "[in]" : "[out]");
    }
    res.detail += bundle_note;  // the bmc engine rebuilds detail and re-appends this note
  }
  // Names consumed by a bundle compare point are MATCHED — the unmatched scans
  // must skip them (per side: the flat base on one, the leaves on the other).
  absl::flat_hash_set<std::string> bundle_out_ref, bundle_out_impl;
  absl::flat_hash_set<std::string> bundle_in_leaves;  // leaf inputs: bound via the base symbol, never minted free
  for (const auto* b : out_bundles) {
    (b->flat_in_ref ? bundle_out_ref : bundle_out_impl).insert(b->base);
    for (const auto& l : b->leaves) {
      (b->flat_in_ref ? bundle_out_impl : bundle_out_ref).insert(l.first);
    }
  }
  for (const auto* b : in_bundles) {
    for (const auto& l : b->leaves) {
      bundle_in_leaves.insert(l.first);
    }
  }
  // Leaf input Vals from the flat symbol: leaf i = flat[W-cum-1 : W-cum-w_i]
  // (first leaf in decl order = MSB). The Vals are unsigned slices; the
  // encoder adopts each decl's local sign at its lookup site.
  auto bundle_leaf_vals = [&](const Port_bundle& b, const cvc5::Term& flat) {
    std::vector<std::pair<std::string, Val>> lv;
    int cum = 0;
    for (const auto& [ln, lw] : b.leaves) {
      const int hi = b.width - 1 - cum;
      const int lo = b.width - cum - lw;
      auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(hi), static_cast<uint32_t>(lo)});
      lv.emplace_back(ln, Val{tm.mkTerm(op, {flat}), lw, false});
      cum += lw;
    }
    return lv;
  };
  // Output-bundle miter terms: each leaf fitted to its DECLARED width (the
  // physical field size), concatenated first-leaf-MSB, against the flat value
  // fitted to W. False when either side's encoded outputs are missing a
  // member — the caller then falls back to unmatched bookkeeping (gates to
  // Unknown, never a false verdict).
  auto bundle_out_terms = [&](const Port_bundle& b, const Encoded& renc, const Encoded& ienc, cvc5::Term& rt, cvc5::Term& it) -> bool {
    const Encoded& flat_e = b.flat_in_ref ? renc : ienc;
    const Encoded& leaf_e = b.flat_in_ref ? ienc : renc;
    auto fv = flat_e.outputs.find(b.base);
    if (fv == flat_e.outputs.end()) {
      return false;
    }
    std::vector<cvc5::Term> parts;
    std::vector<cvc5::Term> planes;  // of the leaves
    bool leaf_x = false;
    parts.reserve(b.leaves.size());
    for (const auto& [ln, lw] : b.leaves) {
      auto lv = leaf_e.outputs.find(ln);
      if (lv == leaf_e.outputs.end()) {
        return false;
      }
      parts.push_back(fit_to(tm, lv->second, lw));
      cvc5::Term u = fit_x_mask_to(tm, lv->second, lw);
      leaf_x |= !u.isNull();
      planes.push_back(u.isNull() ? tm.mkBitVector(static_cast<uint32_t>(lw), 0) : u);
    }
    auto join = [&](const std::vector<cvc5::Term>& bits) { return bits.size() == 1 ? bits[0] : tm.mkTerm(cvc5::Kind::BITVECTOR_CONCAT, bits); };
    cvc5::Term cat = join(parts);
    cvc5::Term flat = fit_to(tm, fv->second, b.width);
    rt = b.flat_in_ref ? flat : cat;
    it = b.flat_in_ref ? cat : flat;
    // The reference's unknown bits accept any value, as in the by-name compare.
    cvc5::Term u = b.flat_in_ref ? fit_x_mask_to(tm, fv->second, b.width) : leaf_x ? join(planes) : cvc5::Term{};
    if (!u.isNull()) {
      const auto keep = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {u});
      rt = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {rt, keep});
      it = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {it, keep});
    }
    return true;
  };

  // ── State windows: a narrower flop paired with a SLICE of a wider one ──────
  // Two state cuts that share a key (same name, or paired by formal.lec.match /
  // a tier-2 pair) but differ in width are otherwise aligned at bit 0: the
  // shared symbol is the narrow value and the wide side holds its extension.
  // That is right for cgen's spare sign bit, but wrong when the narrow flop is
  // the LIVE SLICE of the wide one -- the reference keeps a packed
  // `stages[N:0]` register whose entry 0 is the input and is never stored
  // (bedrock br_delay, br_delay_valid_next), the cleaned design keeps only the
  // stored entries. Offset 0 then compares the wrong bits: BMC seeds the
  // unreset wide flop as zext(narrow) and REFUTES a correct pair, induction
  // never closes.
  // So: encode the wide side alone, find which of its bits can reach any
  // obligation (state_bit_demand), and when every such bit fits a window of
  // the narrow width that does NOT start at bit 0, align the pair there. Both
  // engines then share ONE wide symbol; the narrow side is seeded from its
  // window and the induction step compares exactly the window. A wide bit
  // outside the window reaches nothing this side compares, so leaving it out
  // of the relation cannot hide a difference; a wrong window only costs a
  // proof (the solver still checks every output).
  struct State_window {
    int wide_side = 0;  // 0 = ref, 1 = impl
    int lo = 0;         // window [lo, lo + w_narrow) of the wide flop
    int w_narrow = 0;
    int w_wide = 0;
  };
  absl::flat_hash_map<std::string, State_window> state_windows;
  if (livehd::debug::env<"LHD_LEC_WINDOW_OFF">() == nullptr) {
    Io_name_map<int> sw[2];
    for (int s = 0; s < 2; ++s) {
      for (auto node : (s == 0 ? ref : impl)->occurrences(collapse_gids_ptr).nodes()) {
        if (graph_util::type_op_of(node) != Ntype_op::Flop) {
          continue;
        }
        auto q = node.get_driver_pin(0);
        if (q.is_invalid()) {
          continue;
        }
        const auto key = eff(node.get_hier_name());
        const int w = std::max(1, gu::real_width(q));
        auto [it, inserted] = sw[s].try_emplace(key, w);
        if (!inserted && it->second != w) {
          it->second = -1;  // ambiguous key on its own side: never windowed
        }
      }
    }
    std::vector<std::string> wide_keys[2];
    for (const auto& [key, w0] : sw[0]) {
      auto it = sw[1].find(key);
      if (it == sw[1].end() || w0 <= 0 || it->second <= 0 || w0 == it->second) {
        continue;
      }
      wide_keys[w0 > it->second ? 0 : 1].push_back(key);
    }
    for (int s = 0; s < 2; ++s) {
      if (wide_keys[s].empty()) {
        continue;
      }
      Encoder denc(tm);
      denc.set_encode_deadline(query_deadline);
      denc.set_sub_lib(sub_lib);
      denc.set_name_alias(&name_alias);
      denc.set_collapse_defs(collapse_ptr);
      denc.set_ignore_memory(&opts.ignore_memory);
      denc.set_unobserved_outputs(&opts.unobserved_outputs);
      denc.set_release_unknown(opts.release_unknown);
      denc.set_valid_outputs(&opts.valid_outputs);
      denc.set_state_boxes(state_boxes_ptr);
      denc.set_comb_boxes(comb_boxes_ptr);
      denc.set_force_multi_clock(force_multi_clock);
      denc.set_shared_bbox(&shared_bbox);
      denc.set_box_dead_inputs(&box_dead_inputs);
      denc.set_emit_props(false);
      denc.set_box_keys(s == 0 ? &ref_box_keys : &impl_box_keys);
      denc.set_mem_keys(s == 0 ? &ref_mem_cut_keys : &impl_mem_cut_keys);
      denc.set_undef_read_free(s == 1);
      denc.set_undef_const_free(impl_x_free);
      Encoded de = denc.encode(s == 0 ? ref : impl, nullptr, s == 0 ? "wr_" : "wi_");
      if (!de.ok) {
        continue;
      }
      const auto demand = state_bit_demand(de, wide_keys[s]);
      for (const auto& key : wide_keys[s]) {
        auto dit = demand.find(key);
        if (dit == demand.end() || !dit->second.any()) {
          continue;
        }
        const int w_wide = sw[s].at(key);
        const int w_narrow = sw[1 - s].at(key);
        const int lo_bit = dit->second.lowest();
        const int hi_bit = dit->second.highest();
        if (hi_bit - lo_bit + 1 > w_narrow) {
          continue;  // live bits do not fit the narrow flop: keep the bit-0 alignment
        }
        const int lo = std::min(lo_bit, w_wide - w_narrow);
        if (lo <= 0) {
          continue;  // bit-0 alignment already is this window
        }
        state_windows.emplace(key, State_window{s, lo, w_narrow, w_wide});
        if (livehd::debug::env<"LHD_LEC_DUMP_OBS">() != nullptr) {
          std::fprintf(stderr, "[LEC_WINDOW] %s: %s[%d:%d] (live bits %d..%d of %d) <-> %d-bit %s\n", key.c_str(), s == 0 ? "ref" : "impl", lo + w_narrow - 1,
                       lo, lo_bit, hi_bit, w_wide, w_narrow, s == 0 ? "impl" : "ref");
        }
      }
    }
  }
  // The narrow side's seed for a windowed key: the window of the wide symbol.
  auto window_seed = [&](const Val& wide, const State_window& sw) -> Val {
    auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(sw.lo + sw.w_narrow - 1), static_cast<uint32_t>(sw.lo)});
    Val v{tm.mkTerm(op, {wide.term}), sw.w_narrow, wide.is_signed};
    if (!wide.x_mask.isNull()) {
      v.x_mask = tm.mkTerm(op, {wide.x_mask});
    }
    return v;
  };
  auto window_note = [&]() {
    if (state_windows.empty()) {
      return std::string{};
    }
    std::vector<std::string> names;
    for (const auto& [key, sw] : state_windows) {
      names.push_back(std::format("{}[{}:{}]", display_name(key), sw.lo + sw.w_narrow - 1, sw.lo));
    }
    std::sort(names.begin(), names.end());
    return "; state window(s): narrower flop paired with the live slice " + join_capped(names);
  };

  // ── BMC engine: unroll N cycles from the reset state ──────────────────────
  // The single-step inductive miter (below) assumes an arbitrary equal current
  // state, so it false-REFUTEs on UNREACHABLE states where the two front-ends
  // resolve a don't-care differently. BMC instead starts from the reset state
  // (each flop's constant `initial`, or a shared fresh symbol for a reset-less
  // flop) and chains each design's own next-state forward, so only states
  // reachable within N cycles are explored — sound for that bound (this is what
  // yosys' own lgcheck does with its bounded miter).
  if (opts.engine == "bmc") {
    int N = opts.bound > 0 ? opts.bound : 6;
    const bool sample_effort = is_sampled(opts.effort);
    Input_sampler sampler(tm);
    // Clock inputs keep their free/scheduled role; sampling pins data inputs
    // only (reset inputs are already pinned by the phase).
    absl::flat_hash_set<std::string> sample_clocks;
    if (sample_effort) {
      for (auto* g : {ref, impl}) {
        for (const auto& n : design_clock_inputs(g, collapse_ptr)) {
          sample_clocks.insert(input_of(n));
        }
      }
    }
    // The simulator has no uninterpreted functions. Shared-symbol boxes are free inputs of both designs and their
    // input compares, as in an ordinary BMC run: only a refutation run takes them, whose silence claims nothing.
    const bool uf_boxes = state_boxes_ptr != nullptr || comb_boxes_ptr != nullptr;
    const bool any_box = !shared_bbox.empty() || !opts.collapse.empty() || !opts.trust.empty() || !opts.ignore_memory.empty();
    if (sample_effort && (uf_boxes || (any_box && !opts._refute_only))) {
      res.unsupported = true;
      res.detail += "; sampled testing needs concrete hierarchy and modeled memories (no collapsed/trusted/opaque boxes)";
      return res;
    }
    Encoder enc(tm);
    enc.set_undef_const_free(impl_x_free);
    // Stop before allocating more frames once the shared allowance is spent.
    // A proof check, like sampling, cannot use an unrolling it has no work left to solve.
    enc.set_encode_deadline(query_deadline);
    enc.set_sub_lib(sub_lib);
    enc.set_name_alias(&name_alias);
    enc.set_collapse_defs(collapse_ptr);
    enc.set_ignore_memory(&opts.ignore_memory);
    enc.set_unobserved_outputs(&opts.unobserved_outputs);
    enc.set_release_unknown(opts.release_unknown);
    enc.set_valid_outputs(&opts.valid_outputs);
    enc.set_state_boxes(state_boxes_ptr);
    enc.set_comb_boxes(comb_boxes_ptr);
    enc.set_force_multi_clock(force_multi_clock);
    enc.set_shared_bbox(&shared_bbox);
    enc.set_box_dead_inputs(&box_dead_inputs);

    // ---- FORMAL PHASE SCHEDULE -----------------------
    // One source period becomes FOUR microsteps whenever either design holds a
    // latch, a negedge endpoint or a recognized clock gate. Both sides then run
    // on the SAME time base -- encoding one side phase-scheduled and the other
    // not compares two designs in different time bases, which is the failure the
    // M8 preflight's "declined rather than half-transform" rule exists to stop.
    const auto* clk_forest = opts.clock_forest.empty() ? nullptr : &opts.clock_forest;
    const auto* impl_forest = opts.clock_forest_impl.empty() ? clk_forest : &opts.clock_forest_impl;
    const Phase_plan ref_plan = plan_phases(ref, collapse_ptr, clk_forest, sub_lib);
    const Phase_plan impl_plan = plan_phases(impl, collapse_ptr, impl_forest, sub_lib);
    // A design with only a recognized GATE (no latch, no negedge endpoint) does
    // not need sub-period resolution, but it does need the schedule's chain
    // CANONICALIZATION -- a gate of a gate is what the per-node encoder refuses
    // as "clk_ref is itself derived". Give it the plan at P == 1.
    //
    // `use_phase` MUST imply `use_plan`: running microsteps without handing the
    // encoder the plan leaves it on the legacy path, where a Latch is refused
    // outright -- the schedule gets printed and then silently decides nothing.
    const bool use_plan = opts.phase_sched && (ref_plan.needs_plan() || impl_plan.needs_plan());
    const bool use_phase = use_plan && (ref_plan.multi || impl_plan.multi);
    if (use_plan && (!ref_plan.ok || !impl_plan.ok)) {
      // A schedule REFUSAL decides nothing: it is not a budget problem and a
      // bigger timeout cannot change it, so it must hard-fail like an encoder
      // refusal rather than degrade to an exit-0 "could not decide".
      res.verdict = Verdict::Undecided;
      res.unsupported = true;
      res.detail += "; phase schedule refused: " + (ref_plan.ok ? impl_plan.error : ref_plan.error);
      return res;
    }
    if (use_plan) {
      if (auto clash = plan_root_clash(ref_plan, impl_plan); !clash.empty()) {
        res.verdict = Verdict::Undecided;
        res.unsupported = true;
        res.detail += "; phase schedule refused: " + clash;
        return res;
      }
    }
    // ACTIVE MICROSTEPS. The two latch-close microsteps exist only for
    // CLOCK-ROLE latches; with none, microstep 0 has the same state and the same
    // input snapshot as the rise batch (and 2 the same as the fall), so encoding
    // it separately doubles the unroll to compute values that are equal by
    // construction. Dropping them keeps a plain posedge/negedge design at TWO
    // encodes per period -- the same count `pass.single_edge`'s P=2 slot
    // lowering used -- instead of four.
    std::vector<int> steps;
    if (use_phase) {
      // A microstep is ACTIVE when something happens in it: a clock-role latch
      // closes, or a clock guard is SAMPLED there. The guard half matters and is
      // not hypothetical -- the active-low gate flavour samples before the FALL,
      // and dropping that microstep leaves the guard at its power-on value for
      // the whole run (`phase_clock_gate_invert`).
      const bool need_cl = ref_plan.n_latch_low > 0 || impl_plan.n_latch_low > 0 || ref_plan.n_guard_low > 0 || impl_plan.n_guard_low > 0;
      const bool need_ch = ref_plan.n_latch_high > 0 || impl_plan.n_latch_high > 0 || ref_plan.n_guard_high > 0 || impl_plan.n_guard_high > 0;
      if (need_cl) {
        steps.push_back(static_cast<int>(Phase::Close_low));
      }
      steps.push_back(static_cast<int>(Phase::Rise));
      if (need_ch) {
        steps.push_back(static_cast<int>(Phase::Close_high));
      }
      steps.push_back(static_cast<int>(Phase::Fall));
    } else {
      steps.push_back(-1);  // legacy: one step is one period, no schedule
    }
    // The two OBSERVATION points: the first active microstep of the period (it
    // sees the previous period's fall batch committed) and the first active one
    // after the rise batch.
    const size_t obs_a = 0;
    size_t obs_b = 0;
    for (size_t k = 0; k < steps.size(); ++k) {
      if (steps[k] > static_cast<int>(Phase::Rise)) {
        obs_b = k;
        break;
      }
    }
    const int P = static_cast<int>(steps.size());
    if (use_phase) {
      res.detail += "; phase schedule P=" + std::to_string(P) + " ref[" + ref_plan.describe() + "] impl[" + impl_plan.describe() + "]";
    }

    // Both sides' decls are MERGED (see Top_in): the old "keep the wider, skip
    // the rest" rule discarded the narrower side's sign, which is exactly the
    // fact the sign-slot reconciliation needs.
    using In = Top_in;
    Io_name_map<In> ins;
    auto collect_ins = [&](hhds::Graph* g) {
      auto gio = g->get_io();
      for (const auto& d : gio->get_input_pin_decls()) {
        auto pin = g->get_input_pin(d.name);
        int w = gu::real_width(pin, *gio, d.name);
        if (w == 0) {
          w = 1;
        }
        const bool sgn = pin.is_invalid() ? !gio->is_unsign(d.name) : !graph_util::is_unsign(pin);
        merge_top_in(ins[d.name], w, sgn, opts.hold_input_ranges ? declared_input_range(pin) : std::nullopt);
      }
    };
    collect_ins(ref);
    collect_ins(impl);
    for (const auto& [name, info] : ins) {
      if (info.reconciled()) {
        reconciled_ports.insert(std::string(name));
      }
      if (info.range) {
        ranged_ports.emplace(std::string(name), *info.range);
      }
    }
    disclose_reconciled();

    // Reset-phase setup. A PRIMARY reset input is a TOP-level input name that
    // drives some flop's reset_pin directly; its asserted level is 0 when that
    // flop is active-low (negreset), else 1. (Derived resets — driven by a mux,
    // not a primary input — are not directly controllable and are simply left
    // free.) The top-graph check matters: a subgraph flop's reset driver is the
    // SUBGRAPH's own input pin, and matching its port name against the top-level
    // `ins` map by name alone could pin an unrelated same-named top input
    // (under-exploration -> unsound PROVEN). Subgraph-local resets are left
    // free; the canonical-name fallback below still covers pass-through resets.
    auto reset_negset = detect_resets(opts, ins, {ref, impl});
    const bool phase_reset = opts.phase == "just_reset";
    const bool phase_run = opts.phase == "after_reset";
    // The resets the checked window leaves free instead of released.
    absl::flat_hash_set<std::string> free_resets;
    if (phase_run && opts._released_resets) {
      for (const auto& [name, low] : reset_negset) {
        (void)low;
        if (std::ranges::find(*opts._released_resets, name) == opts._released_resets->end()) {
          free_resets.emplace(name);
        }
      }
    }
    auto collect_state_keys = [&](hhds::Graph* g) {
      std::set<std::string> keys;
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        auto op = graph_util::type_op_of(node);
        if (op == Ntype_op::Flop || (use_plan && op == Ntype_op::Latch)) {
          keys.insert(eff(node.get_hier_name()));
        }
      }
      return keys;
    };
    // With no reset, differently-shaped state has no justified bit-for-bit s0
    // relation. Model the reference's power-on contents as hardware '?' until
    // writes/pipeline flushing make them known. The explicit internal flag
    // still forces this mode for the speculative-pair recovery path.
    const bool state_keys_differ = collect_state_keys(ref) != collect_state_keys(impl);
    const bool init_no_reset = opts.phase == "after_reset" && reset_negset.empty() && (opts._init_no_reset || state_keys_differ);
    // Pipeline flush: a depth-d flop (pipe_min) is a d-stage shift register, and
    // chained flops (e.g. stage[3] feeding a stage[1] add) accumulate latency, so
    // a reset-less pipeline's power-on state needs `latency` cycles of (shared)
    // inputs to flush before the two designs' outputs are input-determined.
    // `pipeline_latency` is the longest flop-weighted path from inputs to any
    // node — MAX over parallel flops, SUM over series (so it never blows up on
    // wide register files the way a flop-count sum would), cycle-guarded so
    // feedback loops don't recurse. Extend the prologue to it: the checked window
    // then compares only flushed, input-determined behavior. (Sound either way —
    // the window still exercises `bound` free-running cycles, and UNDER-flushing
    // can only cause a false REFUTE, never a false PROVEN.)
    bool has_power_on = false, has_state_reset = false;
    for (auto* graph : {ref, impl}) {
      for (auto node : graph->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        const auto op = graph_util::type_op_of(node);
        if (op != Ntype_op::Flop && op != Ntype_op::Latch && op != Ntype_op::Memory) {
          continue;
        }
        const auto reset = graph_util::get_driver_of_sink_name(node, op == Ntype_op::Memory ? "reset" : "reset_pin");
        const bool resets = !reset.is_invalid() && !reset.is_known_false();
        has_state_reset = has_state_reset || resets;
        // The edge-normalization divider starts concretely only to choose
        // clock slots. It is not a source power-on guarantee and must not
        // suppress the design's reset/flush prologue.
        if ((graph == ref || opts.gold_x == "zero") && !resets && !graph_util::is_single_edge_phase_key(eff(node.get_hier_name()))
            && graph_util::get_driver_of_sink_name(node, "initial").is_const()) {
          has_power_on = true;
        }
      }
    }
    // Without an actual reset, flushing an initialized pipeline can erase the
    // only observable difference: an unconditional first write replaces s0.
    // Compare its specified power-on state before advancing a clock instead.
    if (phase_run && has_power_on && !has_state_reset && !reset_negset.empty()) {
      has_state_reset = reset_reaches_state(ref, reset_negset, collapse_gids_ptr) || reset_reaches_state(impl, reset_negset, collapse_gids_ptr);
    }
    const bool check_power_on = phase_run && has_power_on && !has_state_reset;
    int reset_hold = phase_run && !check_power_on ? (opts.reset_cycles > 0 ? opts.reset_cycles : 1) : 0;
    if (phase_run && !check_power_on) {
      int flush = std::max(pipeline_flush_latency(ref), pipeline_flush_latency(impl));
      if (flush > reset_hold) {
        reset_hold = flush;  // flush the deepest pipeline before checking
        if (sample_effort) {
          // A divergence can need up to the flush depth more cycles to reach an
          // output (the hierarchical driver deepens its flat confirmation by the
          // same amount). Sampling only `bound` cycles past a 70-cycle flush
          // never saw lhdsuite matched_filter's broken tap product.
          N += flush;
          // A windowed search looks that far (capped: the cone it solves
          // grows with it) past the cycles it frees.
          sampler.set_horizon(std::clamp(flush / 2, 2, 8));
        }
      }
    }
    int total_cyc = N + reset_hold;  // run: prologue + checked window (and a second reset, see below)

    // state[0]: reset initial per flop (shared equal across designs). In `run`
    // phase we instead start from a FRESH arbitrary equal state and let the
    // reset-hold prologue drive both designs into their reset state — so the
    // checked window genuinely exercises free-running behavior from reset.
    Io_name_map<Val> ref_state, impl_state;
    std::vector<Packed_scalar_bridge> bmc_packed_scalar;
    absl::flat_hash_set<std::string> bank_hold_keys;       // reset-less bank flops: hold across the reset prologue
    absl::flat_hash_set<std::string> ref_power_init_keys;  // ref keys with an explicit power-on value
    size_t unpaired_state_n = 0;                           // state cuts with no counterpart (disclosed in the verdict)
    // Refinement of an uninitialized reference register (owner ruling
    // 2026-10-16): candidates whose REFERENCE flop has neither a power-on value
    // nor a reset pin, paired by key with an equally wide implementation flop
    // (no bit-blast/window bridge), and the keys whose implementation flop has
    // a reset pin. See `adopt_flops` below.
    absl::flat_hash_set<std::string> ref_uninit_flops;
    absl::flat_hash_set<std::string> impl_reset_pin_flops;
    // Some state resets asynchronously on one side and not on the other, as far as the two correspond. The second one: they may,
    // because state without a counterpart resets in both ways.
    bool async_resets_differ = opts._async_resets_differ;
    bool async_resets_mixed = false;
    // The implementation's free power-on values (formal.lec.impl_x=free).
    std::vector<cvc5::Term> impl_free_power_on;
    // The constant `initial` of each implementation flop that HAS a reset pin
    // (first wins, like `init`). Not a power-on value by itself (see
    // power_init); the memory power-on rule below reads it for the flop that
    // holds a memory's storage.
    Io_name_map<Val> impl_reset_flop_init;
    {
      Io_name_map<int> fw;
      Io_name_map<bool> fsgn;  // sign of the NARROWEST decl (the value semantics of the shared init)
      Io_name_map<Val> init;
      Io_name_map<Val> power_init[2];
      // Per-side key sets, for the bit-blast pairing below. `fw` is a UNION, so it
      // cannot tell "this key exists on both sides" from "only one side has it".
      Io_name_map<int> fw_side[2];
      Io_name_map<int32_t> fw_ref_lsb;
      // key -> the hierarchical name it came from (first wins), so the
      // bus-bit bridge below can tell a cell model's state segment apart.
      Io_name_map<std::string> fw_raw[2];
      // Keys with a reset pin on either side: the reset-prologue power-on
      // policy below.
      absl::flat_hash_set<std::string> reset_state_keys;
      // Per side: flops with a constant `initial` (reset or power-on value)
      // and flops with a reset pin.
      absl::flat_hash_set<std::string> side_initial[2], side_reset[2];
      Io_name_map<bool> side_async[2];  // state key -> it resets asynchronously
      int side_ix = 0;
      // A flop's own power-on value. Under formal.lec.impl_x=free the '?' bits
      // of an implementation one are free values.
      auto power_on_of = [&](const hhds::Occurrence_node& node, const std::string& key, int w) {
        auto iv = flop_initial(tm, node, w, opts.gold_x != "zero");
        if (impl_x_free && side_ix == 1 && iv && !iv->x_mask.isNull()) {
          impl_free_power_on.push_back(tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(w)), "p0_" + key));
          iv->term = free_x_bits(tm, *iv, impl_free_power_on.back());
        }
        return iv;
      };
      auto collect_flops = [&](hhds::Graph* g) {
        // NOT fast_hier, despite the opaque scope now being honored by both: `fw` is
        // an explicit min-compare (order-free), but `init` below is FIRST-wins, and
        // eff() = canon_flop_name + alias is NOT injective (see the "canonical name
        // is ambiguous on its side" drop above), so two colliding flops with
        // different reset consts would seed a different power-on value depending on
        // walk order. Both orders are arbitrary there, but this is the shared
        // power-on state of a soundness-critical miter -- do not trade it for memory
        // without first making the collision explicit (detect + drop, like the
        // uncertain-pair path does).
        // Opaque at the collapse set: a collapsed leaf's state is the box's ONE
        // cut, not a set of internal flop cuts (the encoder agrees -- encode.cpp
        // passes the same opaque set explicitly).
        for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {  // descend: cut flops at every level
          const auto nop = graph_util::type_op_of(node);
          // A LATCH is a state cut exactly like a flop under a phase schedule
          // (the encoder seeds and threads it the same way), so its power-on
          // symbol must be SHARED across the two designs here too -- otherwise
          // the two sides start it at different free values and refute.
          if (nop != Ntype_op::Flop && !(use_plan && nop == Ntype_op::Latch)) {
            continue;
          }
          auto q = node.get_driver_pin(0);
          if (q.is_invalid()) {
            continue;
          }
          auto key = eff(node.get_hier_name());  // hier correspondence key (matches encode())
          int w = gu::real_width(q);
          if (w == 0) {
            w = 1;
          }
          // MIN width across both designs: the shared power-on symbol is the
          // VALUE the two flops both hold; a wider decl (cgen's spare-sign-bit
          // reg) EXTENDS it in seed_state per this sign, so its headroom bits
          // start value-consistent instead of ranging free (a free headroom
          // bit has no narrow-side counterpart and spuriously refutes designs
          // whose control reads the flop unmasked before the first real write
          // — see tests/equiv/flop_init_headroom). Widths written by the
          // transition still use each side's full local width, so a REAL
          // wide-vs-narrow divergence is still caught from the first write on.
          if (auto sit = fw_side[side_ix].find(key); sit == fw_side[side_ix].end() || w < sit->second) {
            fw_side[side_ix][key] = w;  // min-wins, exactly like `fw` below
          }
          fw_raw[side_ix].try_emplace(key, node.get_hier_name());
          side_async[side_ix][key] |= has_async_reset(node);
          if (auto lsb = node.base_node().attr(attrs::packed_lsb); side_ix == 0 && lsb.has()) {
            fw_ref_lsb.emplace(key, lsb.get());
          }
          if (auto it = fw.find(key); it == fw.end() || w < it->second) {
            fw[key] = w;
            fsgn[key] = !graph_util::is_unsign(q);
          }
          if (!init.count(key)) {
            if (auto iv = flop_initial(tm, node, w, opts.gold_x != "zero")) {
              init[key] = *iv;
            }
          }
          // Without a reset pin, a constant initial value is a power-on
          // guarantee (including storage lowered from initialized memories).
          // Keep it per side: mapping may complement state or change its names.
          // Its '?' bits become the gold_x=ignore don't-care plane, which is
          // what LecState.PowerOnInitialIsPerDesignWithOrWithoutOtherReset
          // pins -- note this is strictly WEAKER than the shared free symbol
          // the run phase would otherwise give those bits.
          //
          // FIRST-wins, like the shared `init` map above and for the same
          // reason: eff() is NOT injective, so plain assignment would make the
          // pinned power-on state of a soundness-critical miter depend on the
          // occurrence walk order.
          const auto reset_pin = gu::get_driver_of_sink_name(node, "reset_pin");
          const bool has_reset_pin = !reset_pin.is_invalid() && !reset_pin.is_known_false();
          if (nop == Ntype_op::Flop && !has_reset_pin && !power_init[side_ix].count(key)) {
            if (auto iv = power_on_of(node, key, w)) {
              power_init[side_ix][key] = *iv;
            }
          }
          if (nop == Ntype_op::Flop && has_reset_pin && side_ix == 1 && !impl_reset_flop_init.contains(key)) {
            if (auto iv = power_on_of(node, key, w)) {
              impl_reset_flop_init[key] = *iv;
            }
          }
          if (nop == Ntype_op::Flop && has_reset_pin) {
            reset_state_keys.insert(key);
          }
          if (nop == Ntype_op::Flop) {
            if (has_reset_pin) {
              side_reset[side_ix].insert(key);
            }
            if (auto iv = gu::get_driver_of_sink_name(node, "initial"); !iv.is_invalid() && iv.is_const()) {
              side_initial[side_ix].insert(key);
            }
          }
        }
      };
      side_ix = 0;
      collect_flops(ref);
      side_ix = 1;
      collect_flops(impl);
      bmc_packed_scalar = infer_packed_scalar_bridges(fw_side[0], fw_side[1], impl_state_order, fw_raw[1], fw_ref_lsb, opts._state_projections);

      // ── bit-blasted state correspondence ──────────────────────────────────
      // Synthesis can implement ONE N-bit register as N one-bit library DFF
      // cells; pass/abc names each mapped instance after its source register bit,
      // so the impl ends up with cuts `<reg>[0] .. <reg>[N-1]` of width 1 where
      // the ref has a single `<reg>` of width N. The two key sets are then
      // DISJOINT: nothing corresponds, every cone reading the register compares
      // unrelated free symbols, and the def can only come back inconclusive.
      // Pair them here — impl bit i shares bit i of the ref's one symbol — so the
      // rest of the machinery (seeding, threading, the next-state compare below)
      // sees an ordinary correspondence. Deliberately conservative: the ref key
      // must be absent from the impl side, retained bits must be unique and
      // within its width, and no bit key may also exist on the ref. Eliminated
      // bits stay arbitrary on the reference; all outputs remain checked.
      absl::flat_hash_map<std::string, std::vector<std::string>> bitblast;  // ref key -> impl bit keys, LSB first
      absl::flat_hash_set<std::string> bitblast_bits;
      {
        const auto groups = bus_bit_groups(fw_side[1], fw_side[0], fw_raw[1], fw_ref_lsb);
        for (const auto& [key, w] : fw_side[0]) {
          if (w < 1 || fw_side[1].count(key) != 0) {
            continue;
          }
          // The implementation has one cell per literal state bit, named
          // `<key>[i]` (core/bus_name.hpp). Empty slots preserve eliminated
          // reference bits without tying them to implementation state.
          auto grp = groups.find(key);
          if (grp == groups.end() || static_cast<int>(grp->second.size()) != w) {
            continue;
          }
          for (const auto& b : grp->second) {
            if (!b.empty()) {
              bitblast_bits.insert(b);
            }
          }
          bitblast.emplace(key, grp->second);
        }
      }
      // A mapped region's synthetic `sub_<partition-id>` boundary was already
      // inlined by the hierarchy driver. Relate its per-bit cells immediately:
      // unlike an arbitrary suffix guess, this prefix is generated by
      // pass.partition and carries no hardware state or behavioral meaning.
      for (const auto& bridge : bmc_packed_scalar) {
        if (!bridge.structural_partition || bitblast.contains(bridge.wide_key)) {
          continue;
        }
        for (const auto& bit : bridge.bit_keys) {
          bitblast_bits.insert(bit);
        }
        bitblast.emplace(bridge.wide_key, bridge.bit_keys);
      }
      // A state key with NO counterpart on the other side (and not bridged
      // above) gets an INDEPENDENT free `s0_` symbol per side, so the two
      // designs start it at different values and the checked window can
      // "find" a divergence the hardware cannot have. Splitting one N-bit
      // register/latch into N one-bit cells is a legal, purely structural
      // choice -- and cgen's `_cgenN` is a name-COLLISION uniquifier, not a
      // bit-index contract, so the suffix bridge above cannot relate them.
      // The reset prologue does not repair it either: a latch whose reset
      // polarity the prologue never asserts simply HOLDS its arbitrary
      // power-on value (inou/slang/tests/reader/latch_async.v, `qn` vs
      // `qn_cgen1..3`, refuted at checked step 1 on state neither side ever
      // wrote). Seed such state exactly as a reset-less design's power-on
      // state is seeded -- tracked '?' (or a shared canonical zero under
      // gold_x=zero) -- so an unmatched state shape can come back PROVEN or
      // inconclusive, never falsely REFUTED. Strictly narrower than
      // `init_no_reset`: keys that DO correspond keep their exact shared
      // symbol and full proof strength.
      absl::flat_hash_set<std::string> unpaired_state;
      for (int side = 0; side < 2; ++side) {
        for (const auto& kv : fw_side[side]) {
          const auto& key = kv.first;
          if (fw_side[1 - side].count(key) != 0 || bitblast.count(key) != 0 || bitblast_bits.count(key) != 0) {
            continue;
          }
          unpaired_state.insert(key);
        }
      }
      unpaired_state_n = unpaired_state.size();
      {
        // State without a counterpart cannot be compared one by one: an implementation splits, copies and renames it. It is
        // fine when all of it resets the same way, or when both sides have as many asynchronous bits.
        bool unpaired_kind[2] = {false, false};
        int64_t unpaired_async_bits[2] = {0, 0};
        for (int side = 0; side < 2; ++side) {
          for (const auto& [key, async] : side_async[side]) {
            if (auto other = side_async[1 - side].find(key); other != side_async[1 - side].end()) {
              async_resets_differ |= other->second != async;
            } else if (unpaired_state.contains(key)) {
              unpaired_kind[async] = true;
              unpaired_async_bits[side] += async ? fw_side[side].at(key) : 0;
            }
          }
        }
        for (const auto& [key, bits] : bitblast) {
          for (const auto& bit : bits) {
            async_resets_differ |= !bit.empty() && side_async[1][bit] != side_async[0][key];
          }
        }
        async_resets_mixed = unpaired_kind[0] && unpaired_kind[1] && unpaired_async_bits[0] != unpaired_async_bits[1];
        const int ref_mem_reset = memory_async_reset(ref, collapse_gids_ptr);
        const int impl_mem_reset = memory_async_reset(impl, collapse_gids_ptr);
        async_resets_differ |= ref_mem_reset != impl_mem_reset && ((ref_mem_reset | impl_mem_reset) & 2) != 0;
      }
      if (livehd::debug::env<"LHD_LEC_DUMP_FLOPS">() != nullptr) {
        auto dump_keys = [&](hhds::Graph* g, const char* tag) {
          std::set<std::string> keys;
          for (auto node : g->grouped_hierarchy().nodes()) {  // sorted std::set + debug-only: order-free
            if (graph_util::type_op_of(node) != Ntype_op::Flop) {
              continue;
            }
            auto q = node.get_driver_pin(0);
            if (q.is_invalid()) {
              continue;
            }
            auto init_d = graph_util::get_driver_of_sink_name(node, "initial");
            std::string init_text = init_d.is_invalid() ? "absent" : init_d.is_const() ? graph_util::const_of(init_d).to_binary() : "nonconst";
            keys.insert(std::format("[{} init={}] {}  <=  {}", Ntype::get_name(graph_util::type_op_of(node)), init_text, eff(node.get_hier_name()),
                                    node.get_hier_name()));
          }
          for (const auto& k : keys) {
            std::fprintf(stderr, "[LEC_FLOP %s] %s\n", tag, k.c_str());
          }
        };
        dump_keys(ref, "REF");
        dump_keys(impl, "IMPL");
      }
      // A reset prologue starts BEFORE reset has reached the registers, and
      // equal names do not justify equal power-on bits: mapping can invert a
      // reset flop's state while preserving its name (a sync reset folded into
      // a complemented next-state). Whatever samples that arbitrary pre-reset
      // value during the prologue can retain it past reset: a synchronizer in
      // another clock domain, but equally an UNRESET register of the same
      // domain whose load enable reads a reset-bearing flop on the first reset
      // cycle (bedrock br_flow_reg_fwd `pop_data`, BR_REGLN under
      // `!pop_valid && push_valid`; inou/prp/tests/equiv/lec/reset_capture*.v).
      // Sharing s0 there pairs the ref's state with the impl's COMPLEMENT and
      // refutes on a value the hardware leaves undefined. So under a detected
      // reset every reset-bearing key's power-on value is tracked unknown on
      // the reference: the plane clears when the reset lands, and only what
      // was captured from it pre-reset stays masked until its next known
      // write. State no reset ever writes keeps the shared s0 relation: an
      // uncorrelated per-bit unknown plane on it would never clear and would
      // mask every output it reaches.
      const bool reset_prologue = phase_run && !reset_negset.empty();
      for (const auto& [key, w] : fw) {
        if (bitblast_bits.count(key) != 0) {
          continue;  // seeded below as a bit-slice of its N-bit ref counterpart
        }
        Val v;
        const bool synth_init = init_no_reset || unpaired_state.count(key) != 0;
        const bool pre_reset_x = reset_prologue && reset_state_keys.contains(key);
        if (synth_init && opts.gold_x == "zero") {
          v = Val{tm.mkBitVector(static_cast<uint32_t>(w), 0), w, fsgn.at(key)};
        } else if ((!phase_run || livehd::graph_util::is_single_edge_phase_key(key)) && init.count(key)) {
          v = init.at(key);
        } else {
          v = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(w)), "s0_" + key), w, fsgn.at(key)};
        }
        ref_state[key] = v;
        if ((synth_init || pre_reset_x) && opts.gold_x != "zero") {
          // Explicit per-side initial values are restored below.
          // No-reset power-on is hardware '?': preserve an arbitrary value term
          // for dataflow, but mark every REF bit unknown so gold_x=ignore masks
          // only observations still depending on unwritten state. A real write
          // replaces both the value and the X plane in Encoder::encode.
          ref_state[key].x_mask = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(w), 0)});
        }
        impl_state[key] = v;
      }
      // State windows (see State_window above): the shared power-on symbol of
      // a windowed key is the WIDE value; the narrow side starts at its window,
      // not at the low bits. A key that seeds from a known `initial` keeps the
      // legacy fit (that path compares constants, not a free shared symbol).
      for (const auto& [key, swin] : state_windows) {
        auto rit = ref_state.find(key);
        if (rit == ref_state.end() || bitblast_bits.count(key) != 0 || bitblast.count(key) != 0) {
          continue;
        }
        const bool synth_init = init_no_reset || unpaired_state.count(key) != 0;
        const bool pre_reset_x = reset_prologue && reset_state_keys.contains(key);
        if (!synth_init && (!phase_run || livehd::graph_util::is_single_edge_phase_key(key)) && init.count(key)) {
          continue;
        }
        const int W = swin.w_wide;
        Val wv = synth_init && opts.gold_x == "zero" ? Val{tm.mkBitVector(static_cast<uint32_t>(W), 0), W, fsgn.at(key)}
                                                     : Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(W)), "s0w_" + key), W, fsgn.at(key)};
        Val nv = window_seed(wv, swin);
        // The '?' plane is the REFERENCE's (gold_x=ignore), at the ref's width.
        if (!rit->second.x_mask.isNull() || ((synth_init || pre_reset_x) && opts.gold_x != "zero")) {
          const int rw = swin.wide_side == 0 ? W : swin.w_narrow;
          (swin.wide_side == 0 ? wv : nv).x_mask = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(rw), 0)});
        }
        (swin.wide_side == 0 ? wv : nv).is_signed = rit->second.is_signed;
        ref_state[key] = swin.wide_side == 0 ? wv : nv;
        impl_state[key] = swin.wide_side == 0 ? nv : wv;
      }
      // Explicit power-on values take precedence over speculative shared-state
      // correspondence and over the unknown-state policy for uninitialized
      // registers. They also apply during a reset prologue elsewhere in the
      // design; unrelated reset logic cannot erase initialized memory contents.
      //
      // BEFORE the bit-blast slicing below, not after: those slices are derived
      // from `ref_state[parent]` as it stands, so overriding the parent
      // afterwards leaves the impl's one-bit cuts on the OLD (free) symbol
      // while the ref starts at the constant -- a cycle-0 mismatch that refutes
      // a correct pair.
      for (const auto& [key, value] : power_init[0]) {
        ref_state[key] = value;
        ref_power_init_keys.insert(key);
      }
      for (const auto& [key, value] : power_init[1]) {
        impl_state[key] = value;
      }
      // Candidates for the refinement rule: an uninitialized reference flop
      // (no `initial`, no reset pin) paired by key with an equally wide
      // implementation flop. A bridged key (bit-blast, packed/scalar, state
      // window) keeps its bridge's own seeding.
      if (opts.gold_x != "zero") {
        for (const auto& [key, rw] : fw_side[0]) {
          auto iw = fw_side[1].find(key);
          if (iw == fw_side[1].end() || iw->second != rw || side_initial[0].contains(key) || side_reset[0].contains(key) || bitblast.contains(key)
              || bitblast_bits.contains(key) || state_windows.contains(key)) {
            continue;
          }
          ref_uninit_flops.insert(key);
        }
        impl_reset_pin_flops = side_reset[1];
      }
      // An uninitialized reference register against an implementation one with
      // a power-on value: the reference's power-on value is X, any value is
      // allowed, and the implementation's is one of them -- a refinement (owner
      // ruling 2026-10-16). Start the reference at the implementation's value
      // (an exact instance of its X, so nothing is masked) instead of the
      // shared free symbol the implementation no longer holds. The opposite
      // direction (initialized reference, uninitialized implementation) keeps
      // the shared symbol and refutes.
      for (const auto& key : ref_uninit_flops) {
        auto pit = power_init[1].find(key);
        auto rit = ref_state.find(key);
        if (pit == power_init[1].end() || rit == ref_state.end() || rit->second.width != pit->second.width) {
          continue;
        }
        Val v = pit->second;
        v.is_signed = rit->second.is_signed;
        ref_state[key] = v;
      }
      // Bit slices of a bit-blasted register (see the pairing above): the impl's
      // one-bit cut for bit i IS bit i of the ref's N-bit symbol, so the two
      // designs start the register in one shared power-on state and every read
      // of it lines up. Done after the main loop because the parent key must
      // already be seeded (`fw` iteration order is unspecified).
      for (const auto& [pkey, bits] : bitblast) {
        auto pit = ref_state.find(pkey);
        if (pit == ref_state.end()) {
          continue;
        }
        // An eliminated bit (empty slot) of a reference register with no
        // initial value has an undefined power-on value: synthesis may fold a
        // reset-less register bit that is only ever written with a constant
        // (pass/synth state sweep), so the reference keeps it '?' until its
        // first write, as for a reset-less design's power-on state. A write
        // clears the plane, so a reset or real load still checks the bit.
        if (opts.gold_x != "zero" && !side_initial[0].contains(pkey)) {
          const int w = pit->second.width;
          std::string dropped(static_cast<size_t>(w), '0');
          bool any = false;
          for (size_t i = 0; i < bits.size() && static_cast<int>(i) < w; ++i) {
            if (bits[i].empty()) {
              dropped[static_cast<size_t>(w) - 1 - i] = '1';
              any = true;
            }
          }
          if (any) {
            const auto mask = tm.mkBitVector(static_cast<uint32_t>(w), dropped, 2);
            auto& x = pit->second.x_mask;
            x = x.isNull() ? mask : tm.mkTerm(cvc5::Kind::BITVECTOR_OR, {x, mask});
          }
        }
        // COPY: the loop below inserts into ref_state, which may rehash and
        // invalidate `pit` — every later bit would then read a dangling Val.
        const Val parent = pit->second;
        const int pw = parent.width;
        const auto sign_op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(pw - 1), static_cast<uint32_t>(pw - 1)});
        for (size_t i = 0; i < bits.size(); ++i) {
          if (bits[i].empty()) {
            continue;
          }
          Val bv{cvc5::Term{}, 1, false};
          if (static_cast<int>(i) < pw) {
            const auto b = static_cast<uint32_t>(i);
            auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {b, b});
            bv.term = tm.mkTerm(op, {parent.term});
            if (!parent.x_mask.isNull()) {
              bv.x_mask = tm.mkTerm(op, {parent.x_mask});
            }
          } else {
            // headroom bit: the ref value's sign/zero extension
            bv.term = parent.is_signed ? tm.mkTerm(sign_op, {parent.term}) : tm.mkBitVector(1, 0);
            if (!parent.x_mask.isNull()) {
              bv.x_mask = parent.is_signed ? tm.mkTerm(sign_op, {parent.x_mask}) : tm.mkBitVector(1, 0);
            }
          }
          ref_state[bits[i]] = bv;
          if (!power_init[1].contains(bits[i])) {
            impl_state[bits[i]] = bv;
          }
        }
      }
      // Without a reset sequence a register starts at its reset value. The one shared above is the reference's: an
      // implementation that stores the register inverted has its own. A '?' in it is free bits, or the shared value.
      if (!phase_run) {
        for (const auto& [key, value] : impl_reset_flop_init) {
          auto it = impl_state.find(key);
          if (it == impl_state.end() || it->second.width != value.width || state_windows.contains(key) || (!value.x_mask.isNull() && !impl_x_free)) {
            continue;
          }
          const bool is_signed = it->second.is_signed;
          it->second = value;
          it->second.is_signed = is_signed;
        }
      }
      // Matched-reset shared init for each STATEFUL collapsed leaf: both designs
      // start the box's state cut at the SAME symbol (so the box doesn't lose the
      // leaf's reset behavior), then the next-state UF threads it forward — making
      // the leaf's output VARY per cycle (a constant box false-proves a timing diff).
      for (const auto& [bk, box] : state_boxes) {
        std::string state_key = std::string("\x01") + "leafstate:" + bk;
        Val v = init_no_reset && opts.gold_x == "zero"
                    ? Val{tm.mkBitVector(static_cast<uint32_t>(box.state_w), 0), box.state_w, false}
                    : Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(box.state_w)), "s0_" + state_key), box.state_w, false};
        ref_state[state_key] = v;
        if (init_no_reset && opts.gold_x != "zero") {
          ref_state[state_key].x_mask = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(box.state_w), 0)});
        }
        impl_state[state_key] = v;
      }
      // A RESET-LESS register-file BANK (contiguous <base>_0.._N-1 flops with no
      // constant init, e.g. an architectural register file) must HOLD during the
      // reset prologue. The real RTL gates its write by reset (or by a reset flop,
      // so the write cannot fire while reset is asserted), but the BMC seeds every
      // flop free, so cycle 0 evaluates the writeback with a free, un-reset write
      // enable and stores the SHARED bank to a per-design free value — diverging two
      // equal designs on state real reset never touches. Holding the bank across the
      // prologue (reset window) keeps it at its shared initial value, exactly like a
      // gated-by-reset write. Sync-reset pipeline flops (no init, NOT a bank) are
      // left alone — they reset to 0 through their din during the prologue.
      // This hold models writes blocked by an ACTUAL asserted reset. With no
      // detected reset the prologue only advances ordinary RTL; holding a
      // generated name group such as flop_24/flop_28/flop_32 prevents it from
      // reaching its input-driven state and creates a false counterexample.
      if (!reset_negset.empty()) {
        for (const auto& [key, w] : fw) {
          if (init.count(key)) {
            continue;  // has a constant reset value -> resets normally
          }
          auto us = key.rfind('_');
          if (us == std::string::npos || us + 1 >= key.size()) {
            continue;
          }
          std::string idx = key.substr(us + 1);
          if (idx.empty() || !std::all_of(idx.begin(), idx.end(), [](unsigned char c) { return std::isdigit(c); })) {
            continue;
          }
          // Count siblings sharing this base with no init: a >1 contiguous group is a bank.
          std::string base = key.substr(0, us);
          int n = 0;
          for (const auto& [k2, w2] : fw) {
            if (k2.rfind(base + "_", 0) == 0 && !init.count(k2)) {
              auto t = k2.substr(base.size() + 1);
              if (!t.empty() && std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); })) {
                ++n;
              }
            }
          }
          // A bit-blasted register's cuts look exactly like a bank (`<reg>[0]..`,
          // no constant init once abc folds the reset into D) but they are NOT
          // one. The ordinary bitblast bridge excludes same-base splits above.
          // A differently named split (e.g. Pyrope `stage0` against mapped
          // Verilog `stages___q_8..15`) cannot be recognized from the suffix
          // alone. Never apply the bank approximation to a ONE-SIDED key: that
          // holds only one implementation through the reset prologue, defeats
          // its real reset-data cone, and manufactures a reachable CEX. A true
          // same-named bank is present on both sides and starts from the shared
          // symbol, so holding it remains symmetric and sound.
          const bool on_both_sides = fw_side[0].contains(key) && fw_side[1].contains(key);
          if (n > 1 && bitblast_bits.count(key) == 0 && on_both_sides) {
            bank_hold_keys.insert(key);
          }
        }
      }
    }
    std::vector<std::pair<std::string, cvc5::Term>> dbg_init;
    if (livehd::debug::env<"LHD_LEC_DUMP_WIT">() != nullptr) {
      for (const auto& [k, v] : ref_state) {
        dbg_init.emplace_back("init:" + k, v.term);
      }
    }
    struct DbgNs {
      int cyc;
      char side;
      std::string key;
      cvc5::Term t;
    };
    std::vector<DbgNs> dbg_ns;

    // Memory state[0]: one shared array per cut key (corresponding memories
    // collapse to the same initial contents); threaded forward like flop state.
    Io_name_map<cvc5::Term> ref_mem = build_shared_mems("m0_");
    Io_name_map<cvc5::Term> impl_mem = ref_mem;
    Io_name_map<Mem_x_state> ref_mem_x;
    std::set<std::string> bridged_mem_keys;
    // Reference memory key -> the implementation flop that try_bridge tied it
    // to, when that flop is cgen's inline storage OF THIS memory (its name
    // decodes to the memory's name): `reg [N-1:0][W-1:0] __lhdmem_h<hex>_e_data`
    // reads back as one flat flop.
    Io_name_map<std::string> ref_mem_storage_flop;

    // ── Memory <-> single-wide-flop init bridge ───────────────────────────────
    // A behavioral memory (one SMT array) on one design can appear on the OTHER
    // design as ONE packed scalar flop of width size*bits: the slang reader lowers
    // a const-indexed unpacked-array reg `reg [W] d[N]` to a single N*W-bit flop
    // with bit-slice element accesses, while the Pyrope reference keeps it a
    // Memory. (The inductive mem<->flop-bank bridge below matches a memory against
    // N SEPARATE flops; this matches it against ONE wide flop.) Both are
    // uninitialized here, so their initial states are INDEPENDENT free symbols
    // (m0_<key> vs s0_<flop>) and a committed read before any write diverges even
    // though the designs are equivalent. Tie the memory's initial array to
    // array_from_bus(flop_init_bus) — entry i = bus[(i+1)*bits-1 : i*bits], entry
    // 0 in the low bits, matching the encoder's array_from_bus and the slang
    // flat-bus element packing. SOUND: the array becomes a deterministic FUNCTION
    // of the flop's free init symbol (never a constant), so equal designs prove
    // and a divergent written value still refutes on the write path.
    {
      // Per-design memory cut keys (shape-only occ, matching build_shared_mems)
      // plus the canonical hier name the storage-flop bank bridge below keys on.
      struct Mem_cut {
        Mem_sig sig;
        std::string name;
      };
      auto collect_mem_keys = [&](hhds::Graph* g) {
        Io_name_map<Mem_cut> out;
        for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
          if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
            continue;
          }
          Mem_sig sig = read_mem_sig(node);
          if (sig.bits <= 0 || sig.size <= 0) {
            continue;
          }
          out.emplace(mem_cut_key(g, node), Mem_cut{sig, eff(node.get_hier_name())});  // first occurrence wins (matches build_shared_mems)
        }
        return out;
      };
      // Per-design flop cut key -> width (hier-canon key, matching ref_state above).
      auto collect_flop_w = [&](hhds::Graph* g) {
        Io_name_map<int> out;
        // grouped_hierarchy: a max-per-key map build; order-free. Opaque at the
        // collapse set so a collapsed leaf contributes its ONE box cut and not
        // its internal flops -- try_bridge's uniqueness test below counts these.
        for (auto node : g->grouped_hierarchy(collapse_gids_ptr).nodes()) {
          if (graph_util::type_op_of(node) != Ntype_op::Flop) {
            continue;
          }
          auto q = node.get_driver_pin(0);
          if (q.is_invalid()) {
            continue;
          }
          int w = gu::real_width(q);
          if (w == 0) {
            w = 1;
          }
          auto key = eff(node.get_hier_name());
          if (auto it = out.find(key); it == out.end() || w > it->second) {
            out[key] = w;
          }
        }
        return out;
      };
      auto ref_mem_keys = collect_mem_keys(ref);
      auto impl_mem_keys = collect_mem_keys(impl);
      auto ref_flop_w = collect_flop_w(ref);
      auto impl_flop_w = collect_flop_w(impl);

      // Pair a memory owned by ONE design with a UNIQUE same-width wide flop on the
      // other (require uniqueness so an arbitrary width collision does not mis-pair
      // — sound either way, but a mis-pair would leave the block REFUTED, no worse
      // than today's independent-init behavior).
      // A flop nobody reads (a clocked block's blocking temporary: `n = z; ...;
      // z <= n;`) holds no storage, so it is no candidate: tying the memory to
      // it leaves the real storage free and refutes equal designs.
      // Width alone does not make a register the storage (a data path next to an
      // array split into registers has its width too). So a reference that is
      // unknown at the start is tied by name only: without the tie its unknown
      // bits are don't-cares, which needs no counterpart at all.
      const auto same_storage = [](const std::string& flop_key, const std::string& mem_name) {
        return !mem_name.empty() && memory_correspondence_name(flop_key) == memory_correspondence_name(mem_name);
      };
      const auto unwritten_mems = [&](hhds::Graph* g) {
        absl::flat_hash_set<std::string> out;
        for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
          if (graph_util::type_op_of(node) == Ntype_op::Memory && node.has_out_edges() && !graph_util::memory_image_of(node)
              && graph_util::get_driver_of_sink_name(node, "initial").is_invalid()) {
            out.insert(mem_cut_key(g, node));
          }
        }
        return out;
      };
      auto is_storage = [&](hhds::Graph* g, const std::string& flop_key) {
        for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
          if (graph_util::type_op_of(node) == Ntype_op::Flop && eff(node.get_hier_name()) == flop_key && flop_value_is_read(node)) {
            return true;
          }
        }
        return false;
      };
      auto try_bridge = [&](const Io_name_map<Mem_cut>& mem_side, const Io_name_map<Mem_cut>& other_mem_side, const Io_name_map<int>& mem_side_flops,
                            const Io_name_map<int>& other_side_flops, hhds::Graph* other_side, const absl::flat_hash_set<std::string>* ref_unwritten,
                            Io_name_map<std::string>* storage_flop) {
        for (const auto& [mkey, mc] : mem_side) {
          const Mem_sig& sig = mc.sig;
          if (other_mem_side.count(mkey)) {
            continue;  // memory corresponds to a memory -> already shared, no bridge
          }
          auto sit = ref_mem.find(mkey);
          if (sit == ref_mem.end()) {
            continue;  // no shared array was built for this key
          }
          const int64_t total = static_cast<int64_t>(sig.size) * sig.bits;
          std::string cand;
          int n_cand = 0;
          for (const auto& [fk, fw] : other_side_flops) {
            if (fw != total || mem_side_flops.count(fk) || !is_storage(other_side, fk)) {
              continue;  // width mismatch, a flop shared with the memory side, or no storage
            }
            cand = fk;
            ++n_cand;
          }
          if (n_cand != 1) {
            continue;  // no unique wide-flop counterpart
          }
          auto fvit = ref_state.find(cand);
          if (fvit == ref_state.end() || fvit->second.width != total) {
            continue;
          }
          if (opts.gold_x != "zero" && !same_storage(cand, mc.name)
              && (ref_unwritten != nullptr ? ref_unwritten->contains(mkey) : !fvit->second.x_mask.isNull())) {
            continue;
          }
          cvc5::Term bus = fvit->second.term;  // the flop's free init symbol (s0_<flop>)
          cvc5::Term arr = sit->second;        // base = shared free array; entries overwritten below
          for (int i = 0; i < sig.size; ++i) {
            auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>((i + 1) * sig.bits - 1), static_cast<uint32_t>(i * sig.bits)});
            cvc5::Term slice = tm.mkTerm(op, {bus});
            arr = tm.mkTerm(cvc5::Kind::STORE, {arr, tm.mkBitVector(static_cast<uint32_t>(sig.addr_w), static_cast<uint64_t>(i)), slice});
          }
          ref_mem[mkey] = arr;
          impl_mem[mkey] = arr;
          bridged_mem_keys.insert(mkey);
          if (storage_flop != nullptr && !mc.name.empty() && decode_cgen_memory_correspondence(cand) == memory_correspondence_name(mc.name)) {
            (*storage_flop)[mkey] = cand;
          }
        }
      };
      const auto ref_unwritten = unwritten_mems(ref);
      try_bridge(ref_mem_keys, impl_mem_keys, ref_flop_w, impl_flop_w, impl, &ref_unwritten, &ref_mem_storage_flop);  // ref memory <-> impl wide flop
      try_bridge(impl_mem_keys, ref_mem_keys, impl_flop_w, ref_flop_w, ref, nullptr, nullptr);                        // impl memory <-> ref wide flop

      // ── Memory <-> storage-flop bank init bridge ────────────────────────
      // The pass.abc memory=true shape (find_mem_entry_bank): the other design
      // holds the Memory `<mem>` as per-entry flops `<mem>._mem[i]` or their
      // one-bit DFF cells `<mem>._mem[i][b]`. Same construction as the wide-flop
      // bridge above -- entry i of the shared initial array := that entry's
      // power-on symbol (the bit cells concatenated MSB first), so the array is
      // a deterministic FUNCTION of the bank's free init, never a constant:
      // equal designs prove and a divergent written value still refutes on the
      // write path. SOUND only as a total tie, which the finder guarantees.
      // Measured on the lhdtrack lec_netlist flow with memory=true: br_ram_flops_tile refuted both cvc5
      // obligations at checked step 1 (rd_data ref=0xFFFFFFFF impl=0xFFFFFFFE
      // on a read of never-written entry 0 right after reset) and proves with
      // this tie. The inductive engine has its own twin below (the flop-cut
      // miter needs the next-state side as well).
      auto try_bank_bridge = [&](const Io_name_map<Mem_cut>& mem_side, const Io_name_map<Mem_cut>& other_mem_side, const Io_name_map<int>& mem_side_flops,
                                 const Io_name_map<int>& bank_side_flops, bool memory_in_impl) {
        const Mem_bank_index bank_index(bank_side_flops, mem_side_flops, opts._memory_projections, memory_in_impl);
        // A name shared by two memories on the memory side cannot direct a tie.
        absl::flat_hash_map<std::string, int> name_count;
        for (const auto& [mkey, mc] : mem_side) {
          ++name_count[memory_correspondence_name(mc.name)];
        }
        for (const auto& [mkey, mc] : mem_side) {
          if (other_mem_side.count(mkey) || mc.name.empty() || name_count[memory_correspondence_name(mc.name)] != 1) {
            continue;
          }
          auto sit = ref_mem.find(mkey);
          if (sit == ref_mem.end()) {
            continue;  // no shared array was built for this key
          }
          auto bank = find_mem_entry_bank(mc.name, mc.sig, bank_index);
          if (!bank) {
            continue;
          }
          cvc5::Term arr = sit->second;  // base = shared free array; every entry overwritten below
          bool ok = true;
          for (int i = 0; i < mc.sig.size && ok; ++i) {
            const auto ix = static_cast<size_t>(i);
            cvc5::Term entry;
            if (!bank->entry_keys[ix].empty()) {
              auto fv = ref_state.find(bank->entry_keys[ix]);
              if (fv == ref_state.end() || fv->second.width != mc.sig.bits) {
                ok = false;
                break;
              }
              entry = fv->second.term;
            } else {
              for (int b = mc.sig.bits - 1; b >= 0; --b) {  // MSB first, as CONCAT expects
                auto fv = ref_state.find(bank->bit_keys[ix][static_cast<size_t>(b)]);
                if (fv == ref_state.end() || fv->second.width != 1) {
                  ok = false;
                  break;
                }
                entry = entry.isNull() ? fv->second.term : tm.mkTerm(cvc5::Kind::BITVECTOR_CONCAT, {entry, fv->second.term});
              }
            }
            if (!ok) {
              break;
            }
            arr = tm.mkTerm(cvc5::Kind::STORE, {arr, tm.mkBitVector(static_cast<uint32_t>(mc.sig.addr_w), static_cast<uint64_t>(i)), entry});
          }
          if (!ok) {
            continue;
          }
          ref_mem[mkey] = arr;
          impl_mem[mkey] = arr;
          bridged_mem_keys.insert(mkey);
          if (livehd::debug::env<"LHD_LEC_DUMP_FLOPS">() != nullptr) {
            std::fprintf(stderr, "[LEC_MEMBANK bmc] memory '%s' (%dx%d) initial array tied to its storage-flop bank (%s)\n", mc.name.c_str(), mc.sig.size,
                         mc.sig.bits, bank->entry_keys[0].empty() ? "one-bit cells" : "whole entries");
          }
        }
      };
      try_bank_bridge(ref_mem_keys, impl_mem_keys, ref_flop_w, impl_flop_w, false);  // ref memory <-> impl bank
      try_bank_bridge(impl_mem_keys, ref_mem_keys, impl_flop_w, ref_flop_w, true);   // impl memory <-> ref bank
    }

    // A persistent WRITABLE memory may still have comptime power-on contents.
    // Encoder::encode applies `init` directly for ROMs and reset operations,
    // but an ordinary writable memory must consume it exactly once here at
    // state[0]; subsequent cycles thread each side's next_mem normally. Two
    // explicit initializers remain independently observable. With exactly one
    // initialized side, memories follow the flop convention (owner ruling
    // 2026-10-16):
    //   * only the IMPLEMENTATION is initialized: the reference's power-on
    //     contents are X, and choosing them equal to the implementation's is
    //     one instance of that X -- a refinement, so the pair is tied;
    //   * only the REFERENCE is initialized: the implementation's contents are
    //     arbitrary hardware state that the reference does not allow. It keeps
    //     its own (free) array, so a read of an entry neither side wrote
    //     refutes, exactly like an initialized reference register against an
    //     uninitialized implementation one. (Tying the two here was a false
    //     PROVEN-full: `initial mem[i] = 8'h5a` against no initializer.)
    // A `$readmem` image is not an initializer here (collect_memory_inits):
    // it is external state on the shared array.
    // `bin`'s '?' bits read as 0. They are the reference's don't-cares (its
    // ref_mem_x below), and the implementation's are free values under
    // formal.lec.impl_x=free (`free_name` names them).
    auto known_ones = [](std::string bin) {
      std::replace(bin.begin(), bin.end(), '?', '0');
      return bin;
    };
    auto unknown_ones = [](std::string bin) {
      for (auto& ch : bin) {
        ch = ch == '?' ? '1' : '0';
      }
      return bin;
    };
    auto apply_memory_init = [&](cvc5::Term arr, const Mem_sig& sig, const std::string& bin, const std::string& free_name = {}) {
      const auto width = static_cast<uint32_t>(sig.size * sig.bits);
      cvc5::Term bus = tm.mkBitVector(width, known_ones(bin), 2);
      if (!free_name.empty() && bin.contains('?')) {
        impl_free_power_on.push_back(tm.mkConst(tm.mkBitVectorSort(width), free_name));
        bus = tm.mkTerm(cvc5::Kind::BITVECTOR_OR,
                        {bus, tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {impl_free_power_on.back(), tm.mkBitVector(width, unknown_ones(bin), 2)})});
      }
      for (int i = 0; i < sig.size; ++i) {
        auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>((i + 1) * sig.bits - 1), static_cast<uint32_t>(i * sig.bits)});
        arr = tm.mkTerm(cvc5::Kind::STORE, {arr, tm.mkBitVector(static_cast<uint32_t>(sig.addr_w), static_cast<uint64_t>(i)), tm.mkTerm(op, {bus})});
      }
      return arr;
    };
    // `written`: the memories that the design writes, by a port or as a whole (`update`, which is no port and leaves n_wr at 0).
    auto collect_memory_sigs = [&](hhds::Graph* g, absl::flat_hash_set<std::string>& written) {
      Io_name_map<Mem_sig> out;
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
          continue;
        }
        Mem_sig sig = read_mem_sig(node);
        if (sig.bits <= 0 || sig.size <= 0) {
          continue;
        }
        const auto key = mem_cut_key(g, node);
        if (sig.n_wr > 0 || !graph_util::get_driver_of_sink_name(node, "update").is_invalid()) {
          written.insert(key);
        }
        out.emplace(key, sig);
      }
      return out;
    };
    std::set<std::string> memory_image_keys;
    auto collect_memory_types = [&](hhds::Graph* g) {
      Io_name_map<int> out;
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
          continue;
        }
        Mem_sig sig = read_mem_sig(node);
        if (sig.bits <= 0 || sig.size <= 0) {
          continue;
        }
        std::string key = mem_cut_key(g, node);
        int type = -1;
        auto tpin = graph_util::get_driver_of_sink_name(node, "type");
        if (tpin.is_const()) {
          type = static_cast<int>(graph_util::const_of(tpin).to_just_i64());
        }
        if (graph_util::memory_image_of(node)) {
          memory_image_keys.insert(key);
        }
        out.emplace(key, type);
      }
      return out;
    };
    const auto ref_mem_init = collect_memory_inits(ref);
    const auto impl_mem_init = collect_memory_inits(impl);
    absl::flat_hash_set<std::string> ref_mem_written, impl_mem_written;
    const auto ref_mem_sig = collect_memory_sigs(ref, ref_mem_written);
    const auto impl_mem_sig = collect_memory_sigs(impl, impl_mem_written);
    const auto ref_mem_type = collect_memory_types(ref);
    const auto impl_mem_type = collect_memory_types(impl);
    // A reference image against an implementation memory with no image: the
    // implementation starts from its OWN array (collect_memory_images), and
    // the one-sided initializer tie below never adopts the image as X.
    const auto ref_only_images = ref_images_without_impl_image();
    for (const auto& key : ref_only_images) {
      if (auto it = impl_mem.find(key); it != impl_mem.end()) {
        it->second = tm.mkConst(it->second.getSort(), "m0i_" + key);
      }
    }
    std::set<std::string> initialized_mem_keys;
    for (const auto& item : ref_mem_init) {
      initialized_mem_keys.insert(item.first);
    }
    for (const auto& item : impl_mem_init) {
      initialized_mem_keys.insert(item.first);
    }
    for (const auto& key : initialized_mem_keys) {
      const std::string free_name = impl_x_free ? "m0x_" + key : std::string{};
      auto rs = ref_mem.find(key);
      auto is = impl_mem.find(key);
      auto ri = ref_mem_init.find(key);
      auto ii = impl_mem_init.find(key);
      auto rg = ref_mem_sig.find(key);
      auto ig = impl_mem_sig.find(key);
      const bool unspecified_writable_pair = rs != ref_mem.end() && is != impl_mem.end() && rg != ref_mem_sig.end() && ig != impl_mem_sig.end()
                                             && ref_mem_written.contains(key) && impl_mem_written.contains(key) && ref_mem_type.contains(key)
                                             && impl_mem_type.contains(key) && ref_mem_type.at(key) != 2 && impl_mem_type.at(key) != 2
                                             && !ref_only_images.contains(key);
      if (ri != ref_mem_init.end() && ii != impl_mem_init.end() && rs != ref_mem.end() && is != impl_mem.end() && rg != ref_mem_sig.end()
          && ig != impl_mem_sig.end()) {
        // Two specified initial states are independently observable: preserve
        // both so conflicting initializers produce a counterexample.
        rs->second = apply_memory_init(rs->second, rg->second, ri->second);
        is->second = apply_memory_init(is->second, ig->second, ii->second, free_name);
      } else if (ri != ref_mem_init.end() && rs != ref_mem.end() && rg != ref_mem_sig.end()) {
        // The implementation's array stays the free (shared) one: see above.
        rs->second = apply_memory_init(rs->second, rg->second, ri->second);
        // ...unless the implementation holds this memory as cgen's inline
        // storage flop. A memory's initializer is its reset value AND its
        // power-on contents, and cgen spells both (`initial` block + reset
        // arm), but the re-read flop keeps them as one `initial` beside its
        // reset pin, which the flop rule above reads as a reset value only.
        // That flop gets the memory rule: its `initial` is its power-on
        // contents, so the two sides start from their own stated contents
        // (equal or not) rather than initialized against free.
        if (auto sf = ref_mem_storage_flop.find(key); sf != ref_mem_storage_flop.end()) {
          auto fi = impl_reset_flop_init.find(sf->second);
          auto fs = impl_state.find(sf->second);
          if (fi != impl_reset_flop_init.end() && fs != impl_state.end() && fi->second.width == fs->second.width) {
            fs->second = fi->second;
          }
        }
      } else if (ii != impl_mem_init.end() && is != impl_mem.end() && ig != impl_mem_sig.end()) {
        // Do not apply the tie to ROMs: their contents can arrive through a
        // different encoding channel, and a one-sided ROM init must remain
        // observable (lec_mem_init_test).
        auto paired = apply_memory_init(is->second, ig->second, ii->second, free_name);
        is->second = paired;
        if (unspecified_writable_pair) {
          rs->second = paired;
        }
      }
    }

    // The memory twin of `adopt_flops` (see the reset probe below): a writable
    // reference memory with no power-on contents, no reset arm and no image,
    // against the same-keyed implementation memory that a reset defines.
    // The reference's contents after the reset sequence are X, so the checked
    // window starts it at the implementation's contents (owner ruling
    // 2026-10-16). The opposite direction (reset or initialized reference,
    // uninitialized implementation) is untouched and refutes.
    absl::flat_hash_set<std::string> adopt_mems, impl_rst_mems;
    if (((phase_run && reset_hold > 0) || phase_reset) && !reset_negset.empty() && P == 1 && opts.gold_x != "zero") {
      auto mems_with = [&](hhds::Graph* g, std::string_view pin) {
        absl::flat_hash_set<std::string> out;
        for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
          if (graph_util::type_op_of(node) == Ntype_op::Memory && node.has_out_edges() && !graph_util::get_driver_of_sink_name(node, pin).is_invalid()) {
            out.insert(mem_cut_key(g, node));
          }
        }
        return out;
      };
      const auto ref_rst = mems_with(ref, "reset");
      impl_rst_mems = mems_with(impl, "reset");
      // An array written as a whole has its reset in the update; the reset probe below looks for a constant one.
      auto candidates = mems_with(impl, "update");
      candidates.insert(impl_rst_mems.begin(), impl_rst_mems.end());
      for (const auto& key : candidates) {
        // The arrays themselves may not exist yet: an uncollapsed pair's
        // private arrays are minted by the first encode and threaded from
        // there, so the shapes decide here and the step loop checks the sorts.
        auto rg = ref_mem_sig.find(key);
        auto ig = impl_mem_sig.find(key);
        if (rg == ref_mem_sig.end() || ig == impl_mem_sig.end() || rg->second.size != ig->second.size || rg->second.bits != ig->second.bits
            || rg->second.addr_w != ig->second.addr_w || !ref_mem_written.contains(key) || ref_rst.contains(key) || ref_mem_init.contains(key)
            || memory_image_keys.contains(key) || !ref_mem_type.contains(key) || ref_mem_type.at(key) == 2 || !impl_mem_type.contains(key)
            || impl_mem_type.at(key) == 2) {
          continue;
        }
        adopt_mems.insert(key);  // reset-free write ports are checked by the reset probe below
      }
    }

    // An uninitialized reference memory whose storage has no correspondence
    // starts with unknown contents, just like an unmatched reference flop.
    // Independent free arrays and flop symbols otherwise manufacture a
    // counterexample on a read before any write. Keep shared/bridged storage
    // and explicit initial contents observable. The encoder threads this
    // knowledge array and clears written bits, so incorrect writes still
    // refute; only unwritten reference bits are don't-cares under gold_x=ignore.
    // "Shared" means both designs really start from ONE array: the key exists
    // on both sides AND its shape bucket collapsed (build_shared_mems minted
    // it). An uncollapsed bucket keeps the key on both sides with a private
    // free array per design, and a positional pair is a correspondence choice
    // rather than a name claim: for both, unwritten reference entries are as
    // unknown as an unmatched memory's.
    for (const auto& [key, sig] : ref_mem_sig) {
      const bool shared = impl_mem_sig.contains(key) && ref_mem.contains(key) && !positional_mem_keys.contains(key);
      if (shared || bridged_mem_keys.contains(key) || initialized_mem_keys.contains(key) || memory_image_keys.contains(key) || !ref_mem_written.contains(key)
          || !ref_mem_type.contains(key) || ref_mem_type.at(key) == 2) {
        continue;
      }
      if (opts.gold_x == "zero") {
        if (auto it = ref_mem.find(key); it != ref_mem.end()) {
          it->second = tm.mkConstArray(it->second.getSort(), tm.mkBitVector(static_cast<uint32_t>(sig.bits), 0));
        }
      } else {
        ref_mem_x[key] = mem_x_fresh(tm, sig, true, "m0_" + key + ":xep");
      }
    }
    // The '?' bits of a reference memory's stated power-on contents.
    for (const auto& [key, bin] : ref_mem_init) {
      const auto rg = ref_mem_sig.find(key);
      if (opts.gold_x == "zero" || !bin.contains('?') || rg == ref_mem_sig.end() || !ref_mem_written.contains(key) || !ref_mem_type.contains(key)
          || ref_mem_type.at(key) == 2) {
        continue;
      }
      const auto& sig = rg->second;
      ref_mem_x[key]
          = mem_x_restart(tm, mem_x_fresh(tm, sig, false, "m0_" + key + ":xep"), sig, tm.mkTrue(), tm.mkBitVector(static_cast<uint32_t>(sig.bits), 0),
                          tm.mkBitVector(static_cast<uint32_t>(sig.size * sig.bits), unknown_ones(bin), 2));
    }

    // Sync-read (type==1) registered douts: a per-side latency-1 state, threaded
    // forward like memory state. Empty at cycle 0 (encode mints a fresh power-on
    // dout via the cycle prefix, flushed within the reset-hold window); each side
    // carries its OWN keys (a sync memory on one side may correspond to a comb
    // array + external flop on the other, whose latency comes from that flop).
    Io_name_map<Val> ref_reads, impl_reads;

    cvc5::Term bad;
    std::vector<std::pair<std::string, cvc5::Term>> decomp_diffs;  // per-(output,cycle) diffs for decomposed proof
    int uid = 0;                                                   // unique suffix for fresh per-cycle state vars

    // Witness recording: keep each checked cycle's per-output (ref,impl) terms and
    // each cycle's primary-input symbol, so a REFUTED BMC run can report WHICH
    // output diverges at WHICH step under WHAT input trace (the BMC engine, unlike
    // the inductive miter, otherwise emits no counterexample — leaving `lhd lec`
    // with nothing to iterate on). Populated only when witnesses are requested.
    struct Wit_out {
      int cyc;
      std::string name;
      cvc5::Term rv;
      cvc5::Term iv;
    };
    struct Wit_in {
      int cyc;
      std::string name;
      cvc5::Term t;
    };
    std::vector<Wit_out> wit_outs;
    std::vector<Wit_in> wit_ins;
    std::vector<Wit_in> wit_free;  // the implementation's free values (formal.lec.impl_x=free): no input drives them
    size_t free_undef_n = 0;       // ... over all steps
    // Stage-0 cex-debug: per-cycle, per-flop NEXT-state of BOTH sides, paired by
    // canonical key (identical on both designs). On REFUTE the EARLIEST diverging
    // state cut is the ROOT that a diverging output merely inherits. Pure read-only
    // (getValue on already-solved terms — no new SMT terms, no UNKNOWN risk), so it
    // replaces the env-gated LHD_LEC_DUMP_WIT/keep() debug path for localization.
    struct Wit_state {
      int cyc;
      std::string key;
      cvc5::Term rv;
      cvc5::Term iv;
    };
    std::vector<Wit_state> wit_state;
    Io_name_map<std::string> wit_src;  // F7: flop key -> "file:line" (impl side), merged from ie.src_of_key
    // Correspondence completeness: a compare point (primary output or a
    // collapsed-box bbin obligation) present on ONE side only means the two
    // designs did not expose the same compare set — e.g. mismatched box
    // instance counts, or a box the correspondence builder could not pair.
    // Silently skipping it (the old behavior) let an UNSAT return Proven with
    // part of the obligation set never checked, and let a SAT refute through
    // an unjustified shared-box assumption — so the verdict is gated to
    // Unknown below whenever these are non-empty (the inductive engine's rule).
    std::set<std::string> bmc_unmatched_ref, bmc_unmatched_impl;  // ordered: deterministic detail text

    // Reset-written state without a reset pin. A synchronous reset is usually
    // folded into the next-state logic (`busy <= !rst & start`), so the
    // reset_pin census above (reset_state_keys) misses exactly the flops a
    // netlist is most likely to store complemented. Encode the reference's
    // FIRST prologue cycle once more, off the miter, with every reset input
    // bound to its asserted CONSTANT level: a key whose next-state rewrites to
    // a constant is overwritten by that first reset cycle whatever its power-on
    // value was. Its pre-reset value gets the same tracked-unknown reference
    // plane as a reset-pin key (see pre_reset_x above): anything captured from
    // it on that first cycle is hardware-undefined. Detection is a pure rewrite
    // (no solver query, nothing asserted), and a constant next-state IS a total
    // write, so a miss only keeps the shared s0 relation.
    //
    // The same probe of the IMPLEMENTATION's first reset cycle (plus the
    // reset-pin census) tells which state the implementation's reset defines.
    // An uninitialized reference register (no power-on value, no reset pin, no
    // reset-written next-state) against an implementation register that reset
    // defines is a refinement (owner ruling 2026-10-16): the reference's value
    // after the reset sequence is X and any value is allowed, the
    // implementation's included. `adopt_flops` start the checked window at the
    // implementation's value -- an exact instance of that X, so nothing is
    // masked afterwards. The opposite direction (reset-defined reference,
    // uninitialized implementation) is untouched and refutes.
    absl::flat_hash_set<std::string> adopt_flops;
    if ((phase_run || phase_reset) && !reset_negset.empty() && P == 1 && opts.gold_x != "zero") {
      Io_name_map<Val> dry;
      for (const auto& [name, info] : ins) {
        if (bundle_in_leaves.count(name) > 0) {
          continue;
        }
        cvc5::Term t;
        if (auto rit = reset_negset.find(name); rit != reset_negset.end()) {
          t = rit->second ? tm.mkBitVector(static_cast<uint32_t>(info.w), 0) : top_in_ones(tm, info);
        } else {
          t = mint_top_in(tm, info, "rdry_" + std::string(name));
        }
        dry[name] = Val{t, info.w, info.sgn};
      }
      for (const auto* b : in_bundles) {
        cvc5::Term flat;
        if (auto bit = dry.find(b->base); bit != dry.end() && bit->second.width == b->width) {
          flat = bit->second.term;
        } else {
          flat = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(b->width)), "rdry_" + b->base);
          dry[b->base] = Val{flat, b->width, b->flat_signed};
        }
        for (auto& [ln, lv] : bundle_leaf_vals(*b, flat)) {
          dry[ln] = lv;
        }
      }
      Io_name_map<Val> dry_bbox;
      for (const auto& [bk, bv] : shared_bbox) {
        // A proven child's constant output (box_const_outputs) stays constant.
        dry_bbox[bk]
            = bv.term.isBitVectorValue() ? bv : Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(bv.width)), "rdry_bb:" + bk), bv.width, bv.is_signed};
      }
      // The state a probe starts from: any value (a counter that starts at a constant is not written by reset), but the known
      // position of the edge-normalization divider. Each probe runs once per position: a register commits in one of them only.
      const auto probe_state = [&](const Io_name_map<Val>& state, const Io_name_map<cvc5::Term>& divider, Io_name_map<Val>& out, bool any_start = true) {
        for (const auto& [k, v] : state) {
          auto at = divider.find(k);
          out[k] = Val{at != divider.end()                      ? at->second
                       : any_start && v.term.isBitVectorValue() ? tm.mkConst(v.term.getSort(), "rdry_s_" + k)
                                                                : v.term,
                       v.width, v.is_signed};
        }
      };
      const auto divider_start = [&](const Io_name_map<Val>& state) {
        Io_name_map<cvc5::Term> at;
        for (const auto& [k, v] : state) {
          if (graph_util::is_single_edge_phase_key(k)) {
            at[k] = v.term;
          }
        }
        return at;
      };
      constexpr int kMaxDividerSlots = 8;
      // Advances the divider. False = it is back at its start, or unknown.
      const auto divider_next = [&](const Encoded& e, const Io_name_map<Val>& state, Io_name_map<cvc5::Term>& at) {
        bool moved = false;
        for (auto& [k, t] : at) {
          auto next = e.outputs.find("\x01nxt:" + k);
          if (next == e.outputs.end()) {
            return false;
          }
          t = solver.simplify(next->second.term);
          if (!t.isBitVectorValue() || t.getSort() != state.at(k).term.getSort()) {
            return false;
          }
          moved = moved || t != state.at(k).term;
        }
        return moved;
      };
      // What the first reset cycle defines whatever the inputs are, from any state or from the stated power-on one.
      struct Reset_written {
        absl::flat_hash_set<std::string> flops;        // the next state rewrites to a constant
        Io_name_map<cvc5::Term> mems;                  // the whole array is written with this constant ...
        absl::flat_hash_set<std::string> mem_entries;  // ... or some entry of it with one
        Io_name_map<Mem_x_state> mem_x;                // the unknown bits of `mems`, when asked for
      };
      const auto is_const = [&](const cvc5::Term& t) { return !t.isNull() && solver.simplify(t).isBitVectorValue(); };
      auto reset_written = [&](hhds::Graph* g, const Io_name_map<Val>& state, const Io_name_map<std::string>& box_keys,
                               const Io_name_map<std::string>& mem_cut_keys, const Phase_plan& plan, const Io_name_map<cvc5::Term>& mems,
                               const Io_name_map<Val>& reads, const Io_name_map<Mem_sig>& sigs, const char* prefix, bool any_start,
                               const Io_name_map<Mem_x_state>* mem_x = nullptr, const Io_name_map<Val>* inputs = nullptr) {
        Reset_written out;
        auto divider = divider_start(state);
        bool more = true;
        for (int slot = 0; more && slot < kMaxDividerSlots; ++slot) {
          Io_name_map<Val> side_dry = inputs != nullptr ? *inputs : dry;
          probe_state(state, divider, side_dry, any_start);
          enc.set_shared_bbox(&dry_bbox);
          enc.set_emit_props(false);
          enc.set_x_dontcare(mem_x != nullptr);
          enc.set_box_keys(&box_keys);
          enc.set_mem_keys(&mem_cut_keys);
          const bool dry_use_plan = use_plan && (use_phase || plan.needs_plan());
          enc.set_phase_plan(dry_use_plan ? &plan : nullptr, steps[0]);
          enc.set_memory_x_state(mem_x);
          Encoded dre = enc.encode(g, &side_dry, prefix, &mems, &reads);
          enc.set_x_dontcare(false);
          enc.set_memory_x_state(nullptr);
          enc.set_shared_bbox(&shared_bbox);
          if (!dre.ok) {
            return out;
          }
          for (const auto& [name, nv] : dre.outputs) {
            if (name.rfind("\x01nxt:", 0) != 0) {
              continue;
            }
            const std::string key = name.substr(5);
            if (key.empty() || key[0] == '\x01' || divider.contains(key)) {
              continue;  // box state cut
            }
            if (is_const(nv.term)) {
              out.flops.insert(key);
            }
          }
          const auto writes_nothing
              = [&](const auto& wp) { return !wp.wmask.isNull() && solver.simplify(wp.wmask) == tm.mkBitVector(wp.wmask.getSort().getBitVectorSize(), 0); };
          for (const auto& [key, whole] : dre.mem_whole) {
            const auto sig = sigs.find(key);
            if (whole.cond.isNull() || whole.bus.isNull() || solver.simplify(whole.cond) != tm.mkTrue() || sig == sigs.end()) {
              continue;
            }
            const auto bus = solver.simplify(whole.bus);
            const auto ports = dre.mem_wr.find(key);
            if (bus.isBitVectorValue() && (ports == dre.mem_wr.end() || std::ranges::all_of(ports->second, writes_nothing))) {
              out.mems.insert_or_assign(key, bus);
              if (const auto x = dre.next_mem_x.find(key); x != dre.next_mem_x.end() && !x->second.is_null()) {
                out.mem_x.insert_or_assign(key, x->second);
              }
            }
            constexpr int kMaxEntries = 4096;
            const auto bits = static_cast<uint32_t>(sig->second.bits);
            for (int i = 0; i < std::min(sig->second.size, kMaxEntries) && !out.mem_entries.contains(key); ++i) {
              const auto lsb = static_cast<uint32_t>(i) * bits;
              if (is_const(tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {lsb + bits - 1, lsb}), {bus}))) {
                out.mem_entries.insert(key);
              }
            }
          }
          for (const auto& [key, ports] : dre.mem_wr) {
            if (std::ranges::any_of(ports,
                                    [&](const auto& wp) { return is_const(wp.wmask) && !writes_nothing(wp) && is_const(wp.addr) && is_const(wp.din); })) {
              out.mem_entries.insert(key);
            }
          }
          more = divider_next(dre, state, divider);
        }
        return out;
      };
      const auto ref_reset_written = [&](const char* prefix, bool any_start) {
        return reset_written(ref, ref_state, ref_box_keys, ref_mem_cut_keys, ref_plan, ref_mem, ref_reads, ref_mem_sig, prefix, any_start);
      };
      const auto ref_written = ref_reset_written("rdry_", true);
      for (const auto& key : ref_written.flops) {
        if (phase_reset || ref_power_init_keys.contains(key)) {
          continue;  // no step before the reset, or an explicit power-on value (already known)
        }
        auto it = ref_state.find(key);
        if (it == ref_state.end() || !it->second.x_mask.isNull()) {
          continue;
        }
        it->second.x_mask = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(it->second.width), 0)});
        if (livehd::debug::env<"LHD_LEC_DUMP_FLOPS">() != nullptr) {
          std::fprintf(stderr, "[LEC_RESET_WRITTEN] %s: pre-reset value tracked as X on the reference\n", key.c_str());
        }
      }
      // A reference register or memory is uninitialized only when reset does
      // not reach its next state at all: `r <= rst ? init_in : d` is reset to a
      // (non-constant) value, and a memory cleared through its write ports
      // under reset is reset too. Probe the same first cycle once more with
      // every reset input a fresh symbol, and keep the candidates whose
      // next-state (flop) or write ports (memory) do not depend on one.
      Reset_written impl_written;
      if (phase_reset || !ref_uninit_flops.empty() || !adopt_mems.empty()) {
        impl_written = reset_written(impl, impl_state, impl_box_keys, impl_mem_cut_keys, impl_plan, impl_mem, impl_reads, impl_mem_sig, "idry_", true);
      }
      // The reference may define the state itself without any reset: a constant, or a start-up counter that clears an array.
      // That does not wait for the reset to end, so the implementation has to agree with it.
      Reset_written ref_starts;
      if (!ref_uninit_flops.empty() || !adopt_mems.empty()) {
        Io_name_map<Val> rst_probe = dry;
        std::unordered_set<cvc5::Term> reset_syms;
        for (const auto& [name, info] : ins) {
          if (bundle_in_leaves.count(name) == 0 && reset_negset.contains(name)) {
            cvc5::Term t = mint_top_in(tm, info, "rprb_" + std::string(name));
            rst_probe[name] = Val{t, info.w, info.sgn};
            reset_syms.insert(t);
          }
        }
        std::unordered_map<cvc5::Term, bool> memo;  // term -> reaches a reset symbol
        auto reaches_reset = [&](const cvc5::Term& root) {
          if (root.isNull()) {
            return false;
          }
          std::vector<std::pair<cvc5::Term, bool>> stk{
              {root, false}
          };
          while (!stk.empty()) {
            auto [t, expanded] = stk.back();
            stk.pop_back();
            if (memo.contains(t)) {
              continue;
            }
            if (reset_syms.contains(t)) {
              memo.emplace(t, true);
              continue;
            }
            if (!expanded) {
              stk.emplace_back(t, true);
              for (size_t i = 0; i < t.getNumChildren(); ++i) {
                if (!memo.contains(t[i])) {
                  stk.emplace_back(t[i], false);
                }
              }
              continue;
            }
            bool hit = false;
            for (size_t i = 0; i < t.getNumChildren() && !hit; ++i) {
              hit = memo.at(t[i]);
            }
            memo.emplace(t, hit);
          }
          return memo.at(root);
        };
        auto divider = divider_start(ref_state);
        bool more = true;
        for (int slot = 0; more && slot < kMaxDividerSlots; ++slot) {
          probe_state(ref_state, divider, rst_probe);
          enc.set_shared_bbox(&dry_bbox);
          enc.set_emit_props(false);
          enc.set_x_dontcare(false);
          enc.set_box_keys(&ref_box_keys);
          enc.set_mem_keys(&ref_mem_cut_keys);
          const bool probe_use_plan = use_plan && (use_phase || ref_plan.needs_plan());
          enc.set_phase_plan(probe_use_plan ? &ref_plan : nullptr, steps[0]);
          enc.set_memory_x_state(nullptr);
          Encoded pre = enc.encode(ref, &rst_probe, "rprb_", &ref_mem, &ref_reads);
          enc.set_shared_bbox(&shared_bbox);
          if (!pre.ok) {
            ref_uninit_flops.clear();
            adopt_mems.clear();
            break;
          }
          absl::erase_if(ref_uninit_flops, [&](const std::string& key) {
            auto it = pre.outputs.find("\x01nxt:" + key);
            return it == pre.outputs.end() || reaches_reset(it->second.term);
          });
          absl::erase_if(adopt_mems, [&](const std::string& key) {
            const auto ports = pre.mem_wr.find(key);
            const auto whole = pre.mem_whole.find(key);
            const bool has_ports = ports != pre.mem_wr.end() && !ports->second.empty();
            if (!has_ports && whole == pre.mem_whole.end()) {
              return true;  // its writes were not found: keep the conservative pairing
            }
            // `if (rst) m <= 8'h11` is a whole-array write under the reset, not a reset arm.
            if (whole != pre.mem_whole.end()
                && (whole->second.cond.isNull() || whole->second.bus.isNull() || reaches_reset(whole->second.cond) || reaches_reset(whole->second.bus))) {
              return true;
            }
            return has_ports && std::ranges::any_of(ports->second, [&](const auto& wp) {
                     return reaches_reset(wp.addr) || reaches_reset(wp.wmask) || reaches_reset(wp.din);
                   });
          });
          more = divider_next(pre, ref_state, divider);
        }
        absl::erase_if(adopt_mems, [&](const std::string& key) { return !impl_rst_mems.contains(key) && !impl_written.mems.contains(key); });
        if (!ref_uninit_flops.empty() || !adopt_mems.empty()) {
          ref_starts = ref_reset_written("rpwr_", false);
        }
        for (const auto& key : adopt_mems) {
          if (!ref_mem_x.contains(key)) {  // unknown until the first write or the first checked step
            ref_mem_x[key] = mem_x_fresh(tm, ref_mem_sig.at(key), true, "m0_" + key + ":xep");
          }
        }
        absl::erase_if(adopt_mems, [&](const std::string& key) { return ref_starts.mem_entries.contains(key); });
        if (livehd::debug::env<"LHD_LEC_DUMP_MEMS">() != nullptr) {
          for (const auto& key : adopt_mems) {
            std::fprintf(stderr,
                         "[LEC_RESET_REFINE] memory %s: uninitialized on the reference, reset on the implementation; the "
                         "checked window starts at the implementation's contents\n",
                         key.c_str());
          }
        }
      }
      if (!ref_uninit_flops.empty()) {
        for (const auto& key : ref_uninit_flops) {
          if (!ref_written.flops.contains(key) && (impl_reset_pin_flops.contains(key) || impl_written.flops.contains(key))) {
            if (!ref_starts.flops.contains(key)) {
              adopt_flops.insert(key);
            }
            if (livehd::debug::env<"LHD_LEC_DUMP_FLOPS">() != nullptr) {
              std::fprintf(stderr,
                           "[LEC_RESET_REFINE] %s: uninitialized on the reference, reset on the implementation; the checked "
                           "window starts at the implementation's value\n",
                           key.c_str());
            }
            // Until then it is unknown, and so is what other state captures from it during the reset.
            if (auto it = ref_state.find(key); it != ref_state.end() && it->second.x_mask.isNull()) {
              it->second.x_mask = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(it->second.width), 0)});
            }
          }
        }
      }
      if (phase_reset) {
        // A run under reset starts where the reset has acted: a register at its reset value, and an array at the contents the
        // reset writes, not at the power-on ones that no register shows either. An array that takes the same contents without a
        // reset is not reset by it, and a register like that does not start at them.
        auto any_reset = dry;
        for (auto& [name, v] : any_reset) {
          if (reset_negset.contains(name)) {
            v.term = tm.mkConst(v.term.getSort(), "rany_" + std::string(name));
          }
        }
        // Bits the reset writes as unknown are unknown in the reference and any value in the implementation.
        const auto start_at = [&](hhds::Graph* g, const Reset_written& written, const Io_name_map<Val>& state, const Io_name_map<std::string>& box_keys,
                                  const Io_name_map<std::string>& mem_cut_keys, const Phase_plan& plan, const Io_name_map<Val>& reads,
                                  const Io_name_map<Mem_sig>& sigs, const std::string& prefix, Io_name_map<cvc5::Term>& mems) {
          Reset_written out;
          if (written.mems.empty()) {
            return out;
          }
          const auto always = reset_written(g, state, box_keys, mem_cut_keys, plan, mems, reads, sigs, (prefix + "a_").c_str(), true, nullptr, &any_reset);
          const Io_name_map<Mem_x_state> all_known;
          const auto unknown = reset_written(g, state, box_keys, mem_cut_keys, plan, mems, reads, sigs, prefix.c_str(), true, &all_known).mem_x;
          for (const auto& [key, bus] : written.mems) {
            if (always.mems.contains(key)) {
              continue;
            }
            const auto& sig = sigs.at(key);
            const auto addr = static_cast<uint32_t>(sig.addr_w);
            const auto bits = static_cast<uint32_t>(sig.bits);
            const auto x = unknown.find(key);
            auto arr = tm.mkConst(tm.mkArraySort(tm.mkBitVectorSort(addr), tm.mkBitVectorSort(bits)), "m0r_" + key);
            for (uint32_t i = 0; i < static_cast<uint32_t>(sig.size); ++i) {
              const auto at = tm.mkBitVector(addr, uint64_t{i});
              auto word = tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {(i + 1) * bits - 1, i * bits}), {bus});
              if (x != unknown.end()) {
                const auto any = tm.mkConst(tm.mkBitVectorSort(bits), "m0r" + prefix + key + ":" + std::to_string(i));
                word = tm.mkTerm(cvc5::Kind::BITVECTOR_OR, {word, tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {mem_x_read(tm, x->second, at), any})});
              }
              arr = tm.mkTerm(cvc5::Kind::STORE, {arr, at, word});
            }
            mems[key] = arr;
            out.mems[key] = bus;
            if (x != unknown.end()) {
              out.mem_x[key] = x->second;
            }
          }
          return out;
        };
        const auto ref_started = start_at(ref, ref_written, ref_state, ref_box_keys, ref_mem_cut_keys, ref_plan, ref_reads, ref_mem_sig, "rrst_", ref_mem);
        start_at(impl, impl_written, impl_state, impl_box_keys, impl_mem_cut_keys, impl_plan, impl_reads, impl_mem_sig, "irst_", impl_mem);
        for (const auto& [key, bus] : ref_started.mems) {
          ref_mem_x.erase(key);
          if (const auto x = ref_started.mem_x.find(key); x != ref_started.mem_x.end() && opts.gold_x != "zero") {
            ref_mem_x[key] = x->second;
          }
        }
      }
    }

    // formal.lec.second_reset: reset, N steps, a second reset, N steps. The resets are free in the first N steps, which adds a
    // reset of any length at any of them. The steps of a reset are compared too, except where an asynchronous reset stands
    // against a synchronous one: under a phase schedule they land in different phases, so such a pair agrees again only once the
    // reset is over. It sees the second reset as it sees the first one: not compared, as long, and at no other step.
    const absl::flat_hash_set<std::string> always_free_resets = free_resets;
    const int second_reset_at = total_cyc;
    int second_reset_len = 0;  // 0 = no second reset
    const bool second_reset = opts.second_reset && phase_run && !sample_effort && !reset_negset.empty();
    const bool compare_in_reset = P == 1 || !async_resets_differ;
    if (second_reset && async_resets_mixed && !async_resets_differ && !opts._async_resets_equal) {
      // An asynchronous reset is no difference from a synchronous one (lec.md), and here the two may stand against each other.
      // Taken as equal kinds first, which is exact for a design that kept them; a mismatch has to survive the other reading too.
      Lec_options reading = opts;
      reading._final_query = false;
      reading._async_resets_equal = true;
      auto equal = prove_equal_impl(ref, impl, reading, sub_lib, acc);
      if (equal.verdict != Verdict::Refuted) {
        return equal;
      }
      reading._async_resets_equal = false;
      reading._async_resets_differ = true;
      auto differ = prove_equal_impl(ref, impl, reading, sub_lib, acc);
      return differ.verdict == Verdict::Refuted ? equal : differ;
    }
    Query_result first_window;  // under assumptions: the first N steps by themselves
    if (second_reset && opts._second_reset_tail && (opts.assumptions != nullptr || opts.design_assumes)) {
      // An assumption can tie the two: under `assume (!(running && rst))` a second reset at a fixed step leaves only the runs that
      // never leave the first one, or none. So the first N steps are proven without it before they are extended.
      Lec_options first = opts;
      first._second_reset_tail = false;
      first._final_query = false;
      first_window = prove_equal_impl(ref, impl, first, sub_lib, acc);
      if (first_window.verdict != Verdict::Proven) {
        return first_window;
      }
    }
    if (second_reset) {
      if (compare_in_reset) {
        for (const auto& [name, low] : reset_negset) {
          (void)low;
          free_resets.emplace(name);
        }
      }
      if (opts._second_reset_tail) {
        second_reset_len = std::max({1, opts.reset_cycles, compare_in_reset ? 0 : reset_hold});
        total_cyc += second_reset_len + N;
      }
    }
    // The state after the first N steps (prove_packed_scalar_base below).
    Io_name_map<Val> first_window_ref, first_window_impl;
    // Whether one of the resets that the first window would hold released was asserted in the previous step. Null = no.
    cvc5::Term reset_before;
    const auto in_second_reset = [&](int cyc) { return cyc >= second_reset_at && cyc < second_reset_at + second_reset_len; };

    const auto unroll_wall = std::chrono::steady_clock::now();  // STATS (LHD_LEC_SAMPLE_TRACE) only
    // One sampler pass over the unrolling built so far (`cycles` checked steps): the preset's vector count with its
    // searches, or only `probe_traces` simulated random traces, within half of what is left.
    auto sample_unrolling = [&](int cycles, int probe_traces) {
      // Stop sampling a little BEFORE the end of the work allowance (a margin
      // of counted work, kept from the retired wall backstop): the rest of the
      // allowance finishes the query in flight and the witness/report path.
      const auto wall_deadline = opts._work_end != livehd::work_clock::time_point{} ? opts._work_end : query_start + std::chrono::milliseconds(budget_ms);
      const auto report_margin = std::chrono::milliseconds(std::clamp<long long>(budget_ms / 20, 250, 5000));
      auto sample_deadline = wall_deadline - report_margin;
      if (budget_on && probe_traces > 0) {
        const auto now = livehd::work_clock::now();
        sample_deadline = now + (sample_deadline - now) / 2;
      }
      const auto sample_expired = [&]() { return budget_on && livehd::work_clock::now() >= sample_deadline; };
      const auto sample_check = [&](long long cap_ms) {
        // Zero means no extra per-query cap; the total deadline still applies.
        long long ms = cap_ms;
        if (budget_on) {
          const auto left = std::max<long long>(1, std::chrono::duration_cast<std::chrono::milliseconds>(sample_deadline - livehd::work_clock::now()).count());
          ms = cap_ms > 0 ? std::min<long long>(left, cap_ms) : left;
        }
        solver.setOption("reproducible-resource-limit", rlimit_of_ticks(ms));
        if (acc != nullptr) {
          ++acc->checks;
        }
        const auto t0 = livehd::work_clock::now();
        auto cr = solver.checkSat();
        solve_spent += livehd::work_clock::now() - t0;
        res.solve_work = std::chrono::duration_cast<std::chrono::milliseconds>(solve_spent).count();
        return cr;
      };
      sampler.set_cycles(static_cast<uint64_t>(cycles));
      sampler.set_target(static_cast<uint64_t>(probe_traces) * static_cast<uint64_t>(cycles));
      sampler.set_simulate_only(probe_traces > 0);
      if (budget_on) {
        sampler.set_deadline(sample_deadline);
      }
      const auto t0 = std::chrono::steady_clock::now();  // STATS (LHD_LEC_SAMPLE_TRACE) only
      const auto w0 = livehd::work_clock::units();
      auto outcome = sampler.run(solver, bad, opts.effort, sample_check, sample_expired);
      if (livehd::debug::env<"LHD_LEC_SAMPLE_TRACE">() != nullptr) {
        std::fprintf(stderr, "[LEC_SAMPLE] %d checked step(s): %lld work steps before (%lldms), sampled in %lld (%lldms), %s; %s\n", cycles,
                     static_cast<long long>(w0 - livehd::work_clock::units_of(query_start.time_since_epoch())),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t0 - unroll_wall).count()),
                     static_cast<long long>(livehd::work_clock::units() - w0),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()),
                     outcome.mismatch ? "MISMATCH" : "no mismatch", outcome.note.c_str());
      }
      return outcome;
    };
    // A refutation run simulates a few traces of the first 4, 8, 16, ... checked steps while it unrolls: most
    // differences reach an output within a few cycles, long before the flush-extended window (matched_filter: step 9
    // of 76) is built. The full sampler gets the longest window that leaves it a quarter of the allowance.
    cvc5::Result sampled_mismatch;
    constexpr int kProbeTraces = 32;
    int next_probe = opts._refute_only && sample_effort ? 4 : 0;
    const auto unroll_start = livehd::work_clock::units();
    const int64_t unroll_allowance
        = opts._work_end == livehd::work_clock::time_point{} ? INT64_MAX : livehd::work_clock::units_of(opts._work_end - livehd::work_clock::now()) / 4 * 3;

    // Input snapshot for the current HALF period, shared between REF and IMPL.
    // Hoisted out of the loop because a latch-close microstep and the edge batch
    // it precedes share ONE snapshot (rise and fall get independent ones, which
    // is what lets the two batches legitimately sample different `d`).
    Io_name_map<Val> snap_ins;
    // One side of a step. A register shows an asynchronous reset in the step that asserts it, not in the next one as its
    // next-state term has it: `rst ? 0 : q` is `q` for a register that resets to 0. The loop settles the resets that such
    // registers drive in turn; one that clears itself never repeats a term, hence the limit.
    constexpr int kMaxResetRounds = 4;
    const auto encode_step = [&](hhds::Graph* g, const std::string& prefix, bool settle, Io_name_map<Val>& state, Io_name_map<Val>& shared,
                                 const Io_name_map<cvc5::Term>& mems, const Io_name_map<Val>& reads) {
      Encoded out = enc.encode(g, &shared, prefix, &mems, &reads);
      Io_name_map<cvc5::Term> settled;
      for (int round = 0; settle && out.ok && round < kMaxResetRounds; ++round) {
        settle = false;
        for (const auto& [key, reset] : out.async_resets) {
          auto it = state.find(key);
          if (it == state.end() || it->second.width != reset.shown.width) {
            continue;
          }
          auto& active = settled[key];
          if (active == reset.active) {
            continue;
          }
          active = reset.active;
          it->second = reset.shown;
          shared[key] = reset.shown;
          settle = true;
        }
        if (settle) {
          out = enc.encode(g, &shared, prefix, &mems, &reads);
        }
      }
      return out;
    };
    int64_t first_second_reset_diff = -1;  // the decomp_diffs before it are those of the first N steps
    for (int step = 0; step < total_cyc * P; ++step) {
      const int cyc = step / P;                         // SOURCE period: bounds, reset counts and witness indices stay in these
      const size_t si = static_cast<size_t>(step % P);  // index into the ACTIVE microstep list
      const int ms = steps[si];                         // the Phase this encode commits (-1 = legacy)
      // `run` phase: the first `reset_hold` cycles hold reset asserted and are
      // NOT mitered (prologue); the rest are the checked window. `reset` phase:
      // reset asserted on every cycle and every cycle is checked.
      const bool checking = phase_run ? cyc >= reset_hold && (compare_in_reset || !in_second_reset(cyc)) : true;
      if (cyc == second_reset_at && first_second_reset_diff < 0) {
        first_second_reset_diff = static_cast<int64_t>(decomp_diffs.size());
        if (!bmc_packed_scalar.empty()) {
          first_window_ref = ref_state;
          first_window_impl = impl_state;
        }
      }
      // A new symbolic input snapshot at each EDGE HALF: the close-low microstep
      // and the rise batch share one, the close-high microstep and the fall
      // batch share the next. With P == 1 that is every step, unchanged.
      const bool new_snapshot = si == obs_a || si == obs_b;
      // OBSERVATION POINTS: the first active microstep sees the previous
      // period's fall batch committed, and the first active microstep after the
      // rise sees this period's rise batch — exactly "after rise and after
      // fall". Anything later in a batch reads state that batch's edge has not
      // committed yet.
      const bool observe = si == obs_a || si == obs_b;
      // Current state for step i>0 is a FRESH symbol per flop, pinned to the
      // previous step's next-state by a flat equality assertion. Substituting
      // the next-state term directly instead would re-nest the whole transition
      // every cycle (a counter's state becomes (((q+1)+1)...) — cvc5's recursive
      // term walk then stack-overflows past ~13 steps). Fresh-var + assert keeps
      // every cycle's terms shallow; the unrolling lives in the assertion set.
      if (step > 0) {
        Io_name_map<Val> ns_ref, ns_impl;
        auto pin_state = [&](const Io_name_map<Val>& prev_next, Io_name_map<Val>& cur) {
          for (const auto& [key, pv] : prev_next) {
            cvc5::Term s = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(pv.width)), "st" + std::to_string(uid++));
            solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {s, pv.term}));
            Val nv{s, pv.width, pv.is_signed};
            nv.x_mask = pv.x_mask;  // ref X-plane threads across the cycle boundary (impl's is null)
            cur[key] = nv;
          }
        };
        pin_state(ref_state, ns_ref);
        pin_state(impl_state, ns_impl);
        ref_state = std::move(ns_ref);
        impl_state = std::move(ns_impl);

        // Same fresh-var pinning for memory arrays (keeps each cycle's array
        // terms shallow; the unrolling lives in the equality assertions).
        Io_name_map<cvc5::Term> nm_ref, nm_impl;
        auto pin_mem = [&](const Io_name_map<cvc5::Term>& prev_next, Io_name_map<cvc5::Term>& cur) {
          for (const auto& [key, pv] : prev_next) {
            cvc5::Term s = tm.mkConst(pv.getSort(), "ma" + std::to_string(uid++));
            solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {s, pv}));
            cur[key] = s;
          }
        };
        pin_mem(ref_mem, nm_ref);
        pin_mem(impl_mem, nm_impl);
        ref_mem = std::move(nm_ref);
        impl_mem = std::move(nm_impl);

        // First checked cycle: the reference's uninitialized state that the
        // implementation's reset defined starts at the implementation's value
        // (adopt_flops / adopt_mems above). With a second reset it takes that
        // value again after every step that asserts a reset: the implementation
        // cleared it, and nothing may capture the difference.
        const bool first_checked = step == reset_hold * P;
        if (first_checked || (step > reset_hold * P && !reset_before.isNull())) {
          const auto adopt = [&](const cvc5::Term& from, const cvc5::Term& own) {
            return first_checked || own.isNull() ? from : tm.mkTerm(cvc5::Kind::ITE, {reset_before, from, own});
          };
          for (const auto& key : adopt_flops) {
            auto rit = ref_state.find(key);
            auto iit = impl_state.find(key);
            if (rit == ref_state.end() || iit == impl_state.end() || rit->second.width != iit->second.width) {
              continue;
            }
            const auto own_x = rit->second.x_mask;
            rit->second = Val{adopt(iit->second.term, rit->second.term), iit->second.width, rit->second.is_signed};
            if (!first_checked && !own_x.isNull()) {
              rit->second.x_mask = adopt(tm.mkBitVector(static_cast<uint32_t>(iit->second.width), 0), own_x);
            }
          }
          for (const auto& key : adopt_mems) {
            auto rit = ref_mem.find(key);
            auto iit = impl_mem.find(key);
            if (rit == ref_mem.end() || iit == impl_mem.end() || rit->second.getSort() != iit->second.getSort()) {
              continue;
            }
            rit->second = adopt(iit->second, rit->second);
            if (first_checked) {
              ref_mem_x.erase(key);  // later '?' contents stay unknown: that only compares less
            }
          }
        }
      }

      const std::string in_tag = P == 1 ? ("c" + std::to_string(cyc) + "_") : ("c" + std::to_string(cyc) + "h" + std::to_string(si == obs_a ? 0 : 1) + "_");
      if (new_snapshot) {
        snap_ins.clear();
        reset_before = {};
        for (const auto& [name, info] : ins) {
          if (bundle_in_leaves.count(name) > 0) {
            continue;  // bound to extracts of its flat base's symbol below, never an independent free
          }
          cvc5::Term t = mint_top_in(tm, info, in_tag + std::string(name));
          // Phase control: pin a primary reset input to its asserted level during
          // the reset phase / run-prologue, and to its deasserted level in the
          // run-checked window. (active-low reset -> asserted=0, deasserted=all-1.)
          // A free reset is pinned in the prologue and in the second reset only, and one that is free for the second reset
          // alone (formal.lec.second_reset) is released after it.
          const bool assert_reset = phase_reset || (phase_run && (cyc < reset_hold || in_second_reset(cyc)));
          const auto& free_now = second_reset_len > 0 && cyc >= second_reset_at ? always_free_resets : free_resets;
          // A reset that the parent computes is no reset of the whole design: state it does not reach must hold.
          if (auto rit = reset_negset.find(name); second_reset && rit != reset_negset.end() && !always_free_resets.contains(std::string(name))) {
            const auto released = rit->second ? top_in_ones(tm, info) : tm.mkBitVector(static_cast<uint32_t>(info.w), 0);
            const auto asserted = tm.mkTerm(cvc5::Kind::DISTINCT, {t, released});
            reset_before = reset_before.isNull() ? asserted : tm.mkTerm(cvc5::Kind::OR, {reset_before, asserted});
          }
          if (auto rit = reset_negset.find(name); rit != reset_negset.end() && (assert_reset || !free_now.contains(std::string(name)))) {
            const bool negreset = rit->second;
            // asserted level: 0 if active-low else all-ones; deasserted is the dual.
            const bool drive_zero = assert_reset ? negreset : !negreset;
            // all-ones at the port's REAL width, not at the carrier's. When the
            // two sides differ by a sign slot the carrier is a zero-extended
            // narrow core, so all-ones-of-the-carrier is a value the symbol can
            // never take -- and pinning a reset to an impossible level makes the
            // whole solve vacuously unsat, which reads out as a silent PROVEN.
            // (It was already wrong without the sign slot: a 1-bit reset facing a
            // 2-bit declaration got pinned to 2'b11 rather than 1.)
            cvc5::Term lvl = drive_zero ? tm.mkBitVector(static_cast<uint32_t>(info.w), 0) : top_in_ones(tm, info);
            solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {t, lvl}));
          } else if (sample_effort && !sample_clocks.contains(std::string(name))) {
            sampler.add_input(t, cyc, name);
          }
          snap_ins[name] = Val{t, info.w, info.sgn};
          if (opts.witness) {
            // Label the HALF under a phase schedule: rise and fall get
            // independent snapshots, so two entries share one source period and
            // an unlabelled witness renders the same input name twice with
            // different values, which reads as a bug in the witness itself.
            wit_ins.push_back({cyc, P == 1 ? name : (name + (si == obs_a ? "@rise" : "@fall")), t});
          }
        }
        // Input bundles: bind each leaf to its slice of the flat base's per-cycle
        // symbol (minted just above — the base IS a decl on the flat side, so it
        // is always in `ins` at width W). Written into BOTH share maps; only the
        // leaf side declares the names, the other entries are inert.
        for (const auto* b : in_bundles) {
          auto bit = snap_ins.find(b->base);
          cvc5::Term flat;
          if (bit != snap_ins.end() && bit->second.width == b->width) {
            flat = bit->second.term;
          } else {
            // Defensive (unreachable today: the base is a flat-side decl, so
            // collect_ins carries it at exactly W): mint the W-bit symbol here
            // rather than leave the leaves as per-side frees (a per-side free
            // input could produce a spurious SAT -> false REFUTED).
            flat = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(b->width)), in_tag + b->base);
            snap_ins[b->base] = Val{flat, b->width, b->flat_signed};
          }
          for (auto& [ln, lv] : bundle_leaf_vals(*b, flat)) {
            snap_ins[ln] = lv;
          }
        }
      }
      Io_name_map<Val> sh_ref = snap_ins, sh_impl = snap_ins;
      for (const auto& [k, v] : ref_state) {
        sh_ref[k] = v;
      }
      for (const auto& [k, v] : impl_state) {
        sh_impl[k] = v;
      }

      // PER-CYCLE box outputs. A box's outputs are SHARED between the two
      // designs (that is C), but they must be FREE across cycles: one symbol
      // reused for the whole unroll would pin the child's output to a constant,
      // which false-proves a design whose only difference is WHEN that output
      // changes. The `bbin:` obligations are re-checked at every step, so the
      // sharing stays justified step by step.
      //
      // This is also what makes a STATEFUL child need no state cut here: its
      // output is simply a fresh equal-on-both-sides value each cycle,
      // constrained by nothing except that its inputs matched.
      Io_name_map<Val> step_bbox;
      for (const auto& [bk, bv] : shared_bbox) {
        if (bv.term.isBitVectorValue()) {
          step_bbox[bk] = bv;  // a proven child's constant output (box_const_outputs) is constant every step
          continue;
        }
        step_bbox[bk] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(bv.width)), "bb" + std::to_string(step) + ":" + bk), bv.width, bv.is_signed};
        if (sample_effort) {
          sampler.add_free(step_bbox[bk].term, cyc);
        }
      }
      enc.set_shared_bbox(&step_bbox);
      enc.set_emit_props(opts.design_assumes);    // helpers temporarily enable it too
      enc.set_x_dontcare(opts.gold_x != "zero");  // ref X = don't-care (formal.lec.gold_x)
      enc.set_box_keys(&ref_box_keys);            // per-design box correspondence
      enc.set_mem_keys(&ref_mem_cut_keys);
      // At P == 1 the plan only canonicalizes this design's own gate chain.
      // Do not install the other side's need as an empty plan here: an empty
      // plan would take ownership of ordinary inline-gated flops and suppress
      // their legacy clock folding, making them commit unconditionally.  A
      // true multi-phase run still installs both plans because both designs
      // must advance on the shared microstep time base.
      // `use_plan` carries the `formal.phase_sched` gate AND the plan-refusal
      // hard-fail above: without it `phase_sched=false` would still hand the
      // encoder a plan (a REFUSED one, even) while collect_flops/add_flops kept
      // skipping Latch, so the two sides would mint independent latch symbols.
      const bool ref_use_plan = use_plan && (use_phase || ref_plan.needs_plan());
      enc.set_phase_plan(ref_use_plan ? &ref_plan : nullptr, ms);
      enc.set_memory_x_state(&ref_mem_x);
      enc.set_initial_read(opts.gold_x == "zero" ? Encoder::Initial_read::zero : Encoder::Initial_read::unknown);
      const bool settle_resets = second_reset && !async_resets_differ && new_snapshot && cyc >= reset_hold && cyc < second_reset_at + second_reset_len;
      Encoded re = encode_step(ref, "r" + std::to_string(step) + "_", settle_resets, ref_state, sh_ref, ref_mem, ref_reads);
      enc.set_x_dontcare(false);
      enc.set_memory_x_state(nullptr);
      if (!re.ok) {
        res.verdict = Verdict::Undecided;
        res.unsupported = re.unsupported;
        // Out of the shared work allowance: a re-solve runs out again (Query_result::budget_killed).
        res.budget_killed = re.budget_exhausted;
        if (re.budget_exhausted && sample_effort) {
          res.sampling.requested = opts.effort;
        }
        res.detail += re.budget_exhausted ? "; " + re.error : "; ref encode failed: " + re.error;
        return res;
      }
      enc.set_box_keys(&impl_box_keys);
      enc.set_mem_keys(&impl_mem_cut_keys);
      const bool impl_use_plan = use_plan && (use_phase || impl_plan.needs_plan());
      enc.set_phase_plan(impl_use_plan ? &impl_plan : nullptr, ms);
      enc.set_undef_read_free(true);  // the implementation's undefined reads are free values
      enc.set_initial_read(opts.gold_x == "zero" ? Encoder::Initial_read::zero : Encoder::Initial_read::symbolic);
      Encoded ie = encode_step(impl, "i" + std::to_string(step) + "_", settle_resets, impl_state, sh_impl, impl_mem, impl_reads);
      enc.set_undef_read_free(false);
      if (step == 0) {
        ie.free_undef.insert(ie.free_undef.end(), impl_free_power_on.begin(), impl_free_power_on.end());
      }
      free_undef_n += ie.free_undef.size();
      for (const auto& t : ie.free_undef) {
        sampler.add_free(t, cyc);
        if (opts.witness) {
          const auto name = t.getSymbol();  // <step tag>_<name>
          wit_free.push_back({cyc, name.substr(name.find('_') + 1), t});
        }
      }
      if (!ie.ok) {
        res.verdict = Verdict::Undecided;
        res.unsupported = ie.unsupported;
        res.budget_killed = ie.budget_exhausted;
        if (ie.budget_exhausted && sample_effort) {
          res.sampling.requested = opts.effort;
        }
        res.detail += ie.budget_exhausted ? "; " + ie.error : "; impl encode failed: " + ie.error;
        return res;
      }
      // F7: the impl-side flop decl locations (same key set every cycle) — the impl
      // is the design the user edits, so its `file:line` is what the witness names.
      if (opts.witness) {
        for (const auto& [k, loc] : ie.src_of_key) {
          wit_src.try_emplace(k, loc);
        }
      }
      for (const auto& [l, r] : re.equalities) {
        solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
      }
      for (const auto& [l, r] : ie.equalities) {
        solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
      }
      if (opts.design_assumes) {
        assert_design_assumptions(tm, solver, re);
        assert_design_assumptions(tm, solver, ie);
      }
      if (opts.assumptions != nullptr) {
        std::string helper_error;
        if (!assert_monitor_assumptions(tm, solver, enc, opts.assumptions, sh_impl, impl_state, ie, in_tag, helper_error)) {
          res.verdict = Verdict::Undecided;
          res.detail += "; " + helper_error;
          return res;
        }
      }

      // Cut LABELS must stay unique: with P == 4 there are TWO observation
      // points per source period, and the cone pass keys its verdict cache by
      // this name. `12` and `12.f` read as "after rise" and "after fall".
      const std::string cyc_tag = P == 1 ? std::to_string(cyc) : (std::to_string(cyc) + (si == obs_a ? ".f" : ".r"));
      // A collapsed box's `bbin:` compare points are OBLIGATIONS -- they justify
      // the shared output symbols the box hands the surrounding logic -- and the
      // box is read on EVERY microstep, so they must be checked on every
      // microstep. Ordinary outputs are OBSERVATIONS and are compared only at an
      // observation point: comparing them mid-batch reads state the edge they
      // belong to has not committed yet, which is a difference between two
      // CORRECT designs whenever they place a latch differently -- a false
      // REFUTED, not extra rigour.
      auto obligation_only = [&](const std::string& nm) { return !observe && !(nm.rfind("\x02", 0) == 0); };
      if (checking) {
        for (const auto& [name, rv] : re.outputs) {
          if (!name.empty() && (name[0] == '\x01' || name[0] == '\x03' || name[0] == '\x04')) {
            continue;  // next-state / env-gated debug tap / property, not a primary output
          }
          if (obligation_only(name)) {
            continue;
          }
          if (bundle_out_ref.count(name) > 0) {
            continue;  // compared via its leaf<->bus bundle point below (MATCHED)
          }
          auto it = ie.outputs.find(name);
          if (it == ie.outputs.end()) {
            bmc_unmatched_ref.insert(display_name(name));
            continue;
          }
          if (name.rfind("\x02"
                         "bbox:",
                         0)
              == 0) {
            continue;  // two-sided box presence marker: constant on both sides, never a diff
          }
          int w = std::max(rv.width, it->second.width);
          cvc5::Term rfit = fit_to(tm, rv, w);
          cvc5::Term ifit = fit_to(tm, it->second, w);
          if (cvc5::Term u = fit_x_mask_to(tm, rv, w); !u.isNull()) {
            // ref X = don't-care: exclude ref-unknown bits from the compare
            cvc5::Term keep = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {u});
            rfit = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {rfit, keep});
            ifit = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {ifit, keep});
          }
          cvc5::Term diff = tm.mkTerm(cvc5::Kind::DISTINCT, {rfit, ifit});
          bad = bad.isNull() ? diff : tm.mkTerm(cvc5::Kind::OR, {bad, diff});
          decomp_diffs.push_back({name + "@" + cyc_tag, diff});
          if (sample_effort) {
            sampler.add_output_diff(cyc, diff);
          }
          if (opts.witness) {
            wit_outs.push_back({cyc, name, rfit, ifit});
          }
        }
        for (const auto& [name, iv] : ie.outputs) {
          if (!name.empty() && (name[0] == '\x01' || name[0] == '\x03' || name[0] == '\x04')) {
            continue;
          }
          if (obligation_only(name)) {
            continue;
          }
          if (bundle_out_impl.count(name) > 0) {
            continue;  // consumed by a leaf<->bus bundle point (MATCHED)
          }
          if (re.outputs.find(name) == re.outputs.end()) {
            bmc_unmatched_impl.insert(display_name(name));
          }
        }
        // Leaf<->bus output bundles: one compare point per bundle,
        // concat(leaves, first = MSB) vs the flat bus (see bundle_out_terms).
        for (const auto* b : out_bundles) {
          cvc5::Term rt, it2;
          if (!bundle_out_terms(*b, re, ie, rt, it2)) {
            // A member failed to encode on its side: keep the completeness
            // gate honest (Unknown, never a silent skip).
            (b->flat_in_ref ? bmc_unmatched_ref : bmc_unmatched_impl).insert(display_name(b->base));
            continue;
          }
          cvc5::Term diff = tm.mkTerm(cvc5::Kind::DISTINCT, {rt, it2});
          bad = bad.isNull() ? diff : tm.mkTerm(cvc5::Kind::OR, {bad, diff});
          decomp_diffs.push_back({b->base + "@" + cyc_tag, diff});
          if (sample_effort) {
            sampler.add_output_diff(cyc, diff);
          }
          if (opts.witness) {
            wit_outs.push_back({cyc, b->base, rt, it2});
          }
        }
      }

      // Stash each design's next-state terms (built on this cycle's shallow
      // current-state symbols) for the next cycle's fresh-var pinning.
      Io_name_map<Val> rn, in;
      for (const auto& [name, rv] : re.outputs) {
        if (name.rfind("\x01nxt:", 0) == 0) {
          rn[name.substr(5)] = rv;
        }
      }
      for (const auto& [name, iv] : ie.outputs) {
        if (name.rfind("\x01nxt:", 0) == 0) {
          in[name.substr(5)] = iv;
        }
      }
      // During the reset prologue, a reset-less bank (register file) HOLDS — its
      // RTL write is gated by reset, but the encoded next-state used a free, un-reset
      // write enable. Override it to this cycle's current state so the bank keeps its
      // shared initial value through reset (see bank_hold_keys above).
      if (phase_run && cyc < reset_hold && !bank_hold_keys.empty()) {
        for (const auto& key : bank_hold_keys) {
          if (auto it = ref_state.find(key); it != ref_state.end()) {
            rn[key] = it->second;
          }
          if (auto it = impl_state.find(key); it != impl_state.end()) {
            in[key] = it->second;
          }
        }
      }
      if (sample_effort && checking && observe) {
        // Name-paired register next states: sampling LEADS (effort.hpp), never
        // part of `bad`. Ref-X bits are don't-care, exactly as for outputs.
        for (const auto& [k, rv] : rn) {
          auto it = in.find(k);
          if (it == in.end() || rv.term.isNull() || it->second.term.isNull()) {
            continue;
          }
          const int w = std::max(rv.width, it->second.width);
          cvc5::Term rfit = fit_to(tm, rv, w);
          cvc5::Term ifit = fit_to(tm, it->second, w);
          if (cvc5::Term u = fit_x_mask_to(tm, rv, w); !u.isNull()) {
            cvc5::Term keep = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {u});
            rfit = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {rfit, keep});
            ifit = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {ifit, keep});
          }
          sampler.add_state_diff(k, cyc, tm.mkTerm(cvc5::Kind::DISTINCT, {rfit, ifit}));
        }
      }
      if (livehd::debug::env<"LHD_LEC_DUMP_WIT">() != nullptr) {
        auto keep = [&](const std::string& k) {
          return k.find("exmem") != std::string::npos || k.find("ex_mem") != std::string::npos || k.find("idex") != std::string::npos
                 || k.find("id_ex") != std::string::npos || k == "pc" || k.find("taken") != std::string::npos || k.find("nextpc") != std::string::npos;
        };
        for (const auto& [k, v] : rn) {
          if (keep(k)) {
            dbg_ns.push_back({cyc, 'R', k, v.term});
          }
        }
        for (const auto& [k, v] : in) {
          if (keep(k)) {
            dbg_ns.push_back({cyc, 'I', k, v.term});
          }
        }
        for (const auto& [k, v] : re.outputs) {
          if (k.rfind("\x03"
                      "dbg:",
                      0)
              == 0) {
            dbg_ns.push_back({cyc, 'R', k.substr(5), v.term});
          }
        }
        for (const auto& [k, v] : ie.outputs) {
          if (k.rfind("\x03"
                      "dbg:",
                      0)
              == 0) {
            dbg_ns.push_back({cyc, 'I', k.substr(5), v.term});
          }
        }
      }
      if (opts.witness) {
        // Capture every flop's paired next-state for the Stage-0 first-diverging-cut
        // scan (no keep() filter — all flops, both sides, by canonical key).
        for (const auto& [k, rv] : rn) {
          if (auto it = in.find(k); it != in.end()) {
            wit_state.push_back({cyc, k, rv.term, it->second.term});
          }
        }
      }
      ref_state = std::move(rn);
      impl_state = std::move(in);
      ref_mem = std::move(re.next_mem);
      ref_mem_x = std::move(re.next_mem_x);
      impl_mem = std::move(ie.next_mem);
      ref_reads = std::move(re.next_read);
      impl_reads = std::move(ie.next_read);

      if (next_probe == 0 || si + 1 != steps.size()) {
        continue;
      }
      const int64_t unrolled = livehd::work_clock::units() - unroll_start;
      const int64_t period = unrolled / (cyc + 1);  // every period encodes the same logic
      if (cyc == 0 && period * std::min(total_cyc, reset_hold + next_probe) > unroll_allowance) {
        res.detail += std::format("; refutation sampling skipped: {} work steps per cycle, {} left", period, unroll_allowance);
        return res;
      }
      const int checked = cyc + 1 - reset_hold;
      if (checked < 1) {
        continue;
      }
      if (!bmc_unmatched_ref.empty() || !bmc_unmatched_impl.empty()) {
        res.detail += "; refutation sampling skipped: the two designs expose different compare points";
        return res;  // no mismatch of such a pair is a refutation (see the verdict gate below)
      }
      if (bad.isNull() || sampler.input_count() == 0 || checked == N) {
        continue;
      }
      if (unrolled + period > unroll_allowance) {
        N = checked;  // the window that was built
        break;
      }
      if (checked == next_probe) {
        next_probe *= 2;
        auto outcome = sample_unrolling(checked, kProbeTraces);
        if (outcome.unmodeled) {
          res.detail += "; refutation sampling skipped: " + outcome.note;
          return res;  // a solver query per trace would cost what the confirmation costs
        }
        if (outcome.mismatch) {
          sampled_mismatch = outcome.result;
          res.sampling = outcome.report;
          N = checked;
          break;
        }
      }
    }

    // Every Proven that leaves this BMC frame is BOUNDED by construction -- the
    // miter was unrolled N steps and no further -- EXCEPT when the design holds
    // no state at all. A stateless miter has no "deeper cycles": its outputs are
    // a pure function of the current inputs, so one step already decides every
    // step, and calling that bounded would demote every combinational proof in
    // the corpus (measured: most of tests/equiv). State here means a flop/latch
    // cut, a memory array, or a registered read -- if none of the four maps has
    // an entry on either side, there is nothing to unroll.
    //
    // Set once, at the frame, rather than at each verdict site, so a new exit
    // path cannot silently lose the qualifier.
    const bool has_state = !ref_state.empty() || !impl_state.empty() || !ref_mem.empty() || !impl_mem.empty() || !ref_reads.empty() || !impl_reads.empty();
    // A reset input held at one level restricts the claim even without state.
    res.bounded = has_state || free_resets.size() < reset_negset.size();
    const auto second_reset_note = [&]() -> std::string {
      if (!compare_in_reset) {
        return std::format(
            "; {}: every reset at once at step {} for {} step(s), and only the {} step(s) after it compared (under a phase schedule an asynchronous reset lands "
            "in another phase than a synchronous one)",
            kSecond_reset_partly_note, N + 1, second_reset_len, N);
      }
      const auto adopted = adopt_flops.size() + adopt_mems.size();
      return std::format("; {} at any step{}{}", adopted == 0 ? kSecond_reset_note : kSecond_reset_partly_note,
                         second_reset_len == 0 ? "" : std::format(" and at step {} for {} step(s), then {} more", N + 1, second_reset_len, N),
                         adopted == 0 ? "" : std::format("; not over the {} register(s) or memories that only the implementation resets", adopted));
    };
    res.detail = std::string{sample_effort ? "solver=cvc5 (sampled, phase=" : "solver=cvc5 (bmc, phase="} + opts.phase + ", " + std::to_string(N)
                 + (sample_effort ? " trace steps" : " checked steps") + (reset_hold ? " after " + std::to_string(reset_hold) + " reset-hold" : "")
                 + (init_no_reset ? (opts.gold_x == "zero" ? "; synthetic zero initialization (no reset)" : "; synthetic ? initialization (no reset)") : "")
                 + (!init_no_reset && unpaired_state_n > 0 ? "; " + std::to_string(unpaired_state_n) + " unmatched state cut(s) synthetically initialized" : "")
                 + (reset_negset.empty() && opts.phase != "free_toreset" ? "; WARNING no primary reset input found" : "")
                 + (second_reset_len > 0 || (second_reset && compare_in_reset)                 ? second_reset_note()
                    : phase_run && !sample_effort && free_resets.size() == reset_negset.size() ? "; " + std::string{kNo_held_reset_note}
                                                                                               : "")
                 + ")" + bundle_note + free_undef_note(free_undef_n);
    disclose_reconciled();  // this arm ASSIGNS res.detail, so re-append the note
    // Bound bookkeeping for the auto bounded-Proven policy: N checked cycles and
    // the count of (output,cycle) comparisons actually run (0 => vacuous, no PASS).
    res.checked_steps = N;
    res.output_checks = static_cast<int>(decomp_diffs.size());
    res.reset_hold = reset_hold;
    // Incomplete correspondence gates BOTH verdict directions (see the set's
    // declaration): no Proven with unchecked obligations, no Refuted through an
    // unjustified shared-box assumption — only Unknown, with the sets surfaced.
    res.unmatched_ref.assign(bmc_unmatched_ref.begin(), bmc_unmatched_ref.end());
    res.unmatched_impl.assign(bmc_unmatched_impl.begin(), bmc_unmatched_impl.end());
    const bool incomplete = !res.unmatched_ref.empty() || !res.unmatched_impl.empty();
    const bool dead_state_only = internal_state_only(res.unmatched_ref, res.unmatched_impl);
    const bool blocking_incomplete = incomplete && !dead_state_only;
    auto prove_packed_scalar_base = [&]() {
      if (bmc_packed_scalar.empty()) {
        return;
      }
      // A state that the first reset reaches: a second one may establish what the first does not.
      const auto& base_ref = second_reset_len > 0 ? first_window_ref : ref_state;
      const auto& base_impl = second_reset_len > 0 ? first_window_impl : impl_state;
      cvc5::Term relation_bad;
      for (const auto& bridge : bmc_packed_scalar) {
        if (bridge.structural_partition) {
          continue;
        }
        auto wide = base_ref.find(bridge.wide_key);
        if (wide == base_ref.end() || wide->second.width != bridge.total_width()) {
          res.detail += "; packed/scalar base unavailable (wide state missing)";
          return;
        }
        std::vector<cvc5::Term> bits;
        bits.reserve(bridge.bit_keys.size());
        // A hole spans its field at the field's packed offset (as in the
        // inductive twin), not at its index: fields may be wider than one bit.
        std::vector<int> offsets(bridge.bit_keys.size(), 0);
        for (size_t i = 1; i < offsets.size(); ++i) {
          offsets[i] = offsets[i - 1] + bridge.width_at(i - 1);
        }
        for (size_t i = bridge.bit_keys.size(); i-- > 0;) {
          if (bridge.bit_keys[i].empty()) {
            const auto lo = static_cast<uint32_t>(offsets[i]);
            const auto hi = static_cast<uint32_t>(offsets[i] + bridge.width_at(i) - 1);
            bits.push_back(tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {hi, lo}), {wide->second.term}));
            continue;
          }
          auto bit = base_impl.find(bridge.bit_keys[i]);
          if (bit == base_impl.end() || bit->second.width != bridge.width_at(i)) {
            res.detail += "; packed/scalar base unavailable (replica state missing)";
            return;
          }
          bits.push_back(bit->second.term);
        }
        cvc5::Term packed = bits.front();
        for (size_t i = 1; i < bits.size(); ++i) {
          packed = tm.mkTerm(cvc5::Kind::BITVECTOR_CONCAT, {packed, bits[i]});
        }
        cvc5::Term diff = tm.mkTerm(cvc5::Kind::DISTINCT, {wide->second.term, packed});
        relation_bad = relation_bad.isNull() ? diff : tm.mkTerm(cvc5::Kind::OR, {relation_bad, diff});
      }
      if (relation_bad.isNull()) {
        return;  // every bridge was a structural (representation-only) one: nothing speculative to justify
      }
      solver.push();
      solver.assertFormula(relation_bad);
      const auto br = solve_check();
      solver.pop();
      if (br.isUnsat()) {
        res.packed_scalar_base_proven = true;
        res.detail += "; packed/scalar relation reached from reset";
      } else {
        res.detail += br.isSat() ? "; packed/scalar relation not reached at the checked base" : "; packed/scalar base check undecided";
      }
    };
    if (!res.unmatched_ref.empty()) {
      res.detail += "; " + std::to_string(res.unmatched_ref.size()) + " ref-only cut point(s) {" + join_capped(res.unmatched_ref) + "}";
    }
    if (!res.unmatched_impl.empty()) {
      res.detail += "; " + std::to_string(res.unmatched_impl.size()) + " impl-only cut point(s) {" + join_capped(res.unmatched_impl) + "}";
      res.detail += bbin_models_hint(res.unmatched_impl);
    }
    // A sampled mismatch satisfies every assumption itself, and a refutation run claims nothing else.
    if (!opts._refute_only && (opts.assumptions != nullptr || opts.design_assumes)) {
      cvc5::Result ar = solve_check();
      if (ar.isUnsat() && second_reset_len > 0 && first_window.verdict == Verdict::Proven) {
        first_window.solve_work += res.solve_work;
        first_window.detail += std::format("; the active assumptions exclude a reset at step {}", N + 1);
        return first_window;
      }
      if (!ar.isSat()) {
        res.verdict = Verdict::Undecided;
        res.detail += ar.isUnsat() ? "; active assumption set is CONTRADICTORY (every comparison holds vacuously)"
                                   : "; active assumption consistency check undecided" + cvc5_undecided_detail(ar, opts.work_budget);
        return res;
      }
    }
    if (bad.isNull()) {
      // NOTHING entered the miter. Never a proof: an empty comparison is the
      // absence of evidence, not evidence of equivalence. Flagged so the driver
      // hard-fails rather than degrading into the tolerated exit-0 inconclusive.
      res.nothing_compared = true;
      res.verdict = Verdict::Undecided;
      res.detail
          += incomplete ? "; no COMMON outputs to compare (correspondence incomplete)" : "; nothing to compare: neither side exposes an output or state cell";
      return res;
    }
    if (sampled_mismatch.isNull() && sample_effort && !blocking_incomplete && sampler.input_count() > 0) {
      Input_sampler::Outcome outcome;
      if (opts._refute_only) {
        // A simulated trace costs far less than a search: draw many before the searches spend the allowance (dino: one
        // trace in 250 shows its ALU bug, in about 1 s).
        outcome = sample_unrolling(N, 1024);
      }
      if (!outcome.mismatch && !outcome.unmodeled) {
        outcome = sample_unrolling(N, 0);
      }
      if (!outcome.note.empty()) {
        res.detail += "; sampling: " + outcome.note;
      }
      solver.setOption("reproducible-resource-limit", rlimit_of_ticks(static_cast<long long>(std::max(0, opts.work_budget)) * 1000));
      res.sampling = outcome.report;
      if (outcome.mismatch) {
        sampled_mismatch = outcome.result;  // keep the same model for the normal witness path
      } else {
        res.tested = outcome.report.passed();
        res.verdict = Verdict::Undecided;
        res.bounded = false;
        res.checked_steps = 0;  // sampled traces are not an exhaustive BMC check
        res.detail += std::format("; {} input vector(s) over {} sampled trace(s) ({} partially pinned), no mismatch", outcome.report.vectors,
                                  outcome.report.traces, outcome.report.partial);
        if (!outcome.reason.empty()) {
          res.detail += "; stopped: " + outcome.reason;
          if (outcome.reason == "work_budget exhausted") {
            res.detail += std::format("={}s", opts.work_budget);  // the spelling every budget gate greps for
          }
        }
        deliver_final(opts, res);
        return res;
      }
      // A design with no free data input has exactly one trace per reset: the
      // ordinary bounded check below is already exhaustive for it.
    }
    if (opts._refute_only && sampled_mismatch.isNull()) {
      res.verdict = Verdict::Undecided;
      res.detail += "; no input to sample";
      return res;
    }
    // Decomposed proof: a monolithic `bad` = OR of every (output,cycle) diff is a
    // single huge miter that cvc5's eager bitblast can choke on (UNKNOWN) for a
    // complex pipeline. Proving each diff UNSAT independently is the SAME proof
    // (OR is UNSAT iff every disjunct is) but each query is small and focused, so
    // the easy outputs discharge instantly and only the genuinely-hard cone is
    // ever the bottleneck. Opt-in via LHD_LEC_DECOMP; on the first SAT/unknown we fall
    // through to the monolithic solve so the existing witness path is unchanged.
    std::string before_second_reset;  // what is known when only the part after it stays open
    if (sampled_mismatch.isNull() && (lec_decompose_try(opts.decompose) || livehd::debug::env<"LHD_LEC_DECOMP">() != nullptr)) {
      bool all_unsat = true;
      int64_t proven = 0;
      std::string cut_why;  // why the first non-discharged cut did not discharge
      for (const auto& [dn, dt] : decomp_diffs) {
        solver.push();
        solver.assertFormula(dt);
        cvc5::Result dr = solve_check();
        solver.pop();
        if (!dr.isUnsat()) {
          all_unsat = false;  // SAT or undecided -> let the monolithic solve decide + build the witness
          cut_why = dr.isSat() ? " (cut " + dn + " DIFFERS; no witness without the monolithic solve)"
                               : " (cut " + dn + " undecided" + cvc5_undecided_detail(dr, opts.work_budget) + ")";
          if (second_reset_len > 0 && proven >= first_second_reset_diff) {
            before_second_reset = std::format("; no difference in the {} step(s) before the second reset", N);
          }
          break;
        }
        ++proven;
      }
      if (all_unsat) {
        if (blocking_incomplete) {
          res.verdict = Verdict::Undecided;
          res.detail += "; matched portion EQUIVALENT (only the unmatched cut points above remain)";
        } else {
          res.verdict = Verdict::Proven;
          if (dead_state_only) {
            res.detail += "; one-sided internal state is unobservable from every common obligation";
          }
        }
        if (res.verdict == Verdict::Proven) {
          prove_packed_scalar_base();
        }
        return res;
      }
      if (!lec_decompose_fallback(opts.decompose)) {
        // decompose=true (diagnostic): a cut did not discharge; do NOT spend time on
        // the monolithic solve (this mode exists to isolate the hard cone fast).
        res.verdict = Verdict::Undecided;
        res.detail += "; decomposed: a cut did not discharge" + cut_why + " (monolithic skipped: formal.lec.decompose=true, escalation disabled)"
                      + before_second_reset;
        return res;
      }
      // auto: fall through to the monolithic solve for a definitive verdict + witness.
    }
    cvc5::Result r = sampled_mismatch;
    if (r.isNull()) {
      solver.push();
      solver.assertFormula(bad);
      r = solve_check();
    }
    if (r.isUnsat()) {
      solver.pop();
      if (blocking_incomplete) {
        res.verdict = Verdict::Undecided;
        res.detail += "; matched portion EQUIVALENT (only the unmatched cut points above remain)";
      } else {
        res.verdict = Verdict::Proven;
        if (dead_state_only) {
          res.detail += "; one-sided internal state is unobservable from every common obligation";
        }
        prove_packed_scalar_base();
      }
    } else if (r.isSat()) {
      // A concrete reachable divergence is a genuine refutation only when the
      // correspondence is complete; with unmatched cut points the divergence can
      // be an artifact of a one-sided shared-box symbol, so report Unknown (the
      // witness below still surfaces the divergence for iteration).
      if (incomplete) {
        res.verdict = Verdict::Undecided;
        res.detail += "; matched portion DIFFERS (witness below; may be an artifact of the unmatched cut points)";
      } else {
        res.verdict = Verdict::Refuted;
      }
      if (livehd::debug::env<"LHD_LEC_DUMP_WIT">() != nullptr) {
        for (const auto& [nm, t] : dbg_init) {
          cvc5::Term vv = solver.getValue(t);
          if (!vv.isNull()) {
            std::fprintf(stderr, "[LEC_WIT] %s = %s\n", nm.c_str(), vv.getBitVectorValue(10).c_str());
          }
        }
        for (const auto& wi : wit_ins) {
          cvc5::Term vv = solver.getValue(wi.t);
          if (!vv.isNull() && vv.getBitVectorValue(10) != "0") {
            std::fprintf(stderr, "[LEC_IN] cyc=%d %s = %s\n", wi.cyc, wi.name.c_str(), vv.getBitVectorValue(10).c_str());
          }
        }
        for (const auto& o : wit_outs) {
          cvc5::Term rval = solver.getValue(o.rv);
          cvc5::Term ival = solver.getValue(o.iv);
          if (rval.isNull() || ival.isNull()) {
            continue;
          }
          auto rs = rval.getBitVectorValue(10);
          auto is = ival.getBitVectorValue(10);
          if (o.cyc == 4 || rs != is) {
            std::fprintf(stderr, "[LEC_WIT] cyc=%d OUT %s ref=%s impl=%s%s\n", o.cyc, o.name.c_str(), rs.c_str(), is.c_str(), rs != is ? "  <<DIFF" : "");
          }
        }
        for (const auto& d : dbg_ns) {
          cvc5::Term vv = solver.getValue(d.t);
          if (!vv.isNull()) {
            std::fprintf(stderr, "[LEC_NS] cyc=%d %c %s = %s\n", d.cyc, d.side, d.key.c_str(), vv.getBitVectorValue(10).c_str());
          }
        }
      }
      // Build the counterexample: the EARLIEST checked step that diverges (the
      // origin of the bug — later steps just inherit it), the diverging outputs
      // there (ref vs impl decimal values), and the primary-input trace driving
      // them up to that step. This is what `lhd lec` surfaces so the user can
      // localize the mismatch and replay it.
      auto join_ordered = [](const std::vector<std::string>& toks, size_t cap) {
        std::string out;
        size_t shown = std::min(cap, toks.size());
        for (size_t i = 0; i < shown; ++i) {
          if (!out.empty()) {
            out += ", ";
          }
          out += toks[i];
        }
        if (toks.size() > cap) {
          out += ", (+" + std::to_string(toks.size() - cap) + " more)";
        }
        return out;
      };
      int first_bad = -1;
      for (const auto& o : wit_outs) {
        cvc5::Term rval = solver.getValue(o.rv);
        cvc5::Term ival = solver.getValue(o.iv);
        if (rval.isNull() || ival.isNull()) {
          continue;
        }
        if (rval.getBitVectorValue(10) != ival.getBitVectorValue(10) && (first_bad < 0 || o.cyc < first_bad)) {
          first_bad = o.cyc;
        }
      }
      if (first_bad >= 0) {
        std::vector<std::string> dtoks;
        for (const auto& o : wit_outs) {
          if (o.cyc != first_bad) {
            continue;
          }
          cvc5::Term rval = solver.getValue(o.rv);
          cvc5::Term ival = solver.getValue(o.iv);
          if (rval.isNull() || ival.isNull()) {
            continue;
          }
          auto rs = rval.getBitVectorValue(10);
          auto is = ival.getBitVectorValue(10);
          if (rs != is) {
            dtoks.push_back(display_name(o.name) + "(ref=" + rs + " impl=" + is + ")");
          }
        }
        std::sort(dtoks.begin(), dtoks.end());
        auto value_toks = [&](const std::vector<Wit_in>& trace) {
          std::vector<std::string> toks;
          for (const auto& in : trace) {
            if (in.cyc > first_bad) {
              continue;  // trace only up to the first diverging step
            }
            cvc5::Term v = solver.getValue(in.t);
            if (v.isNull()) {
              continue;
            }
            std::string lbl = in.cyc < reset_hold ? ("rst" + std::to_string(in.cyc)) : ("s" + std::to_string(in.cyc - reset_hold + 1));
            toks.push_back(lbl + "." + display_name(in.name) + "=" + v.getBitVectorValue(10));
          }
          std::sort(toks.begin(), toks.end());
          return toks;
        };
        const auto itoks = value_toks(wit_ins);
        const auto ftoks = value_toks(wit_free);
        // Stage-0: the EARLIEST diverging internal STATE cut — the ROOT a diverging
        // output merely inherits. A state computed at cycle C is the value going
        // INTO cycle C+1; report it as the root when it diverges no later than the
        // inherited output (state_bad+1 <= first_bad). Pure getValue, no new terms.
        int state_bad = -1;
        std::string state_tok;
        for (const auto& s : wit_state) {
          if (state_bad >= 0 && s.cyc >= state_bad) {
            continue;  // can't beat the current earliest
          }
          cvc5::Term rval = solver.getValue(s.rv);
          cvc5::Term ival = solver.getValue(s.iv);
          if (rval.isNull() || ival.isNull()) {
            continue;
          }
          auto rs = rval.getBitVectorValue(10);
          auto is = ival.getBitVectorValue(10);
          if (rs != is) {
            state_bad = s.cyc;
            state_tok = display_name(s.key) + "(ref=" + rs + " impl=" + is + ")";
          }
        }
        std::string root;
        if (state_bad >= 0 && state_bad + 1 <= first_bad) {
          // wit_state iterates a hash map, so state_tok is an ARBITRARY member of
          // the earliest diverging cycle's cut set — collect ALL cuts diverging at
          // that same cycle (sorted) so the witness names the true root set, not a
          // hash-order pick (a single wide-fanin bug diverges many flops at once).
          // F7: strip the multi-stage \x02p<k> suffix to the base flop key, then
          // look up the impl-side "file:line" for the source-mapped root clause.
          auto src_for = [&](const std::string& key) -> std::string {
            std::string base = key;
            if (auto p = base.find("\x02p"); p != std::string::npos) {
              base = base.substr(0, p);
            }
            auto it = wit_src.find(base);
            return it == wit_src.end() ? std::string{} : it->second;
          };
          std::vector<std::string> rtoks;
          for (const auto& s : wit_state) {
            if (s.cyc != state_bad) {
              continue;
            }
            cvc5::Term rval = solver.getValue(s.rv);
            cvc5::Term ival = solver.getValue(s.iv);
            if (rval.isNull() || ival.isNull()) {
              continue;
            }
            auto rs = rval.getBitVectorValue(10);
            auto is = ival.getBitVectorValue(10);
            if (rs != is) {
              std::string loc = src_for(s.key);
              rtoks.push_back(display_name(s.key) + (loc.empty() ? "" : " (" + loc + ")") + "(ref=" + rs + " impl=" + is + ")");
              // Record the FIRST diverging state cut as the machine-readable root cut
              // (simfail JSON) — the state the diverging output inherits.
              if (res.trace.root_cycle < 0) {
                res.trace.root_key = display_name(s.key);
                res.trace.root_cycle = state_bad;
                res.trace.root_ref = rs;
                res.trace.root_impl = is;
                res.trace.root_src = loc;
              }
            }
          }
          std::sort(rtoks.begin(), rtoks.end());
          std::string slbl = state_bad < reset_hold ? ("rst" + std::to_string(state_bad)) : ("s" + std::to_string(state_bad - reset_hold + 1));
          root = "earliest diverging STATE cut(s) (root): " + join_ordered(rtoks, 16) + " — state after step " + slbl + " (the diverging output inherits it); ";
        }
        res.witness = root + "first divergence at checked step " + std::to_string(first_bad - reset_hold + 1) + "/"
                      + std::to_string(second_reset_len > 0 ? total_cyc - reset_hold : N) + ": " + join_ordered(dtoks, 32);
        if (!itoks.empty()) {
          res.witness += " @ inputs " + join_ordered(itoks, 64);
        }
        if (!ftoks.empty()) {
          res.witness += " " + std::string(kFree_undef_label) + join_ordered(ftoks, 16);
        }
        // Structured, UNCAPPED reproduction trace (the display witness above caps
        // its input tokens): every primary input's value for each cycle up to the
        // first divergence, grouped by cycle, so `lhd lec` can regenerate the exact
        // driving sequence into a Pyrope testbench (simfail_<top>.prp). Same getValue
        // reads as the display witness — read-only on already-solved terms.
        res.trace.reset_cycles = reset_hold;
        res.trace.diverge_cycle = first_bad;
        res.trace.diverge_outputs = dtoks;
        res.trace.cycles.assign(static_cast<size_t>(first_bad) + 1, Witness_cycle{});
        for (int c = 0; c <= first_bad; ++c) {
          res.trace.cycles[static_cast<size_t>(c)].reset_asserted = c < reset_hold || in_second_reset(c);
        }
        for (const auto& in : wit_ins) {
          if (in.cyc < 0 || in.cyc > first_bad) {
            continue;
          }
          cvc5::Term v = solver.getValue(in.t);
          if (v.isNull()) {
            continue;
          }
          Witness_in wi;
          wi.name = in.name;
          wi.value = v.getBitVectorValue(10);
          wi.width = static_cast<int>(in.t.getSort().getBitVectorSize());
          auto& cycle = res.trace.cycles[static_cast<size_t>(in.cyc)];
          if (free_resets.contains(in.name)) {
            cycle.reset_asserted = cycle.reset_asserted || (wi.value == "0") == reset_negset.find(in.name)->second;
          }
          cycle.inputs.push_back(std::move(wi));
        }
      }
    } else {
      res.verdict = Verdict::Undecided;
      res.detail += "; checkSat undecided" + cvc5_undecided_detail(r, opts.work_budget) + before_second_reset;
    }
    deliver_final(opts, res);
    return res;
  }

  // Shared primary inputs: one symbolic BV per input name (union of both
  // designs). Both encodings reuse these terms, so "equal inputs" is structural
  // (the miter constrains nothing on the inputs -> they range freely). The symbol
  // is built at the MAX real-width seen across the two designs: the readers can
  // disagree on a bus's width by a sign-bit slot (the "bit-width trap"), and
  // sharing at the max keeps the extra bit FREE (sound) — sharing at the min
  // would constrain it (false PROVE), truncating it in the encoder drops it
  // (false REFUTE, e.g. an input 0x80 -> 0).
  Io_name_map<Val> shared;
  // Per-side key/width sets, for the bit-blast pairing after add_flops runs:
  // `shared` alone cannot tell "both sides have this key" from "only one does".
  Io_name_map<int> ind_side[2];
  Io_name_map<int32_t> ind_ref_lsb;
  Io_name_map<std::string> ind_raw[2];  // key -> hierarchical name (see fw_raw)
  struct Scalar_power_on {
    std::string bits;  // LSB first, including any literal unknown bits
    bool is_signed;
  };
  Io_name_map<Scalar_power_on> ind_power_on[2];
  int ind_side_ix = 0;
  // Reference flops with an `initial` driver (reset or power-on value): its
  // bits as State_word::start spells them ('x' for a non-constant value). The
  // constant-state step after encoding holds a bit only where this allows it.
  absl::flat_hash_map<std::string, std::string> ind_ref_start;
  // Reference flops' `initial` driver: the constant's serialization, "?" for a
  // non-constant one (merged-state candidates must agree on it).
  absl::flat_hash_map<std::string, std::string> ind_ref_init_text;
  // Implementation flops' `initial` driver, spelled like ind_ref_init_text (replicated-state candidates must agree).
  absl::flat_hash_map<std::string, std::string> ind_impl_init_text;
  // Input bundles FIRST: one flat symbol per base; the leaves are bound to its
  // extracts, so both sides range over the SAME input space (no extra freedom,
  // no lost bits). add_inputs below keeps any name already present at an
  // equal-or-wider width, so these entries survive the union build (detection
  // and add_inputs read widths through the same graph utility).
  for (const auto* b : in_bundles) {
    cvc5::Term flat = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(b->width)), b->base);
    shared[b->base] = Val{flat, b->width, b->flat_signed};
    for (auto& [ln, lv] : bundle_leaf_vals(*b, flat)) {
      shared[ln] = lv;
    }
  }
  // SCAN both designs before minting anything. The old shape minted inside the
  // per-design loop and `continue`d on the wider entry, which threw away the
  // narrower side's declared SIGN -- the one fact the sign-slot reconciliation
  // needs (see Top_in). Bundle bases pre-seeded above still win via the
  // equal-or-wider guard at mint time.
  Io_name_map<Top_in> top_ins;
  auto scan_inputs = [&](hhds::Graph* g) {
    auto gio = g->get_io();
    for (const auto& d : gio->get_input_pin_decls()) {
      auto pin = g->get_input_pin(d.name);
      int w = gu::real_width(pin, *gio, d.name);
      if (w == 0) {
        w = 1;
      }
      const bool sgn = pin.is_invalid() ? !gio->is_unsign(d.name) : !graph_util::is_unsign(pin);
      merge_top_in(top_ins[d.name], w, sgn, opts.hold_input_ranges ? declared_input_range(pin) : std::nullopt);
    }
  };
  scan_inputs(ref);
  scan_inputs(impl);
  for (const auto& [name, info] : top_ins) {
    if (auto it = shared.find(name); it != shared.end() && it->second.width >= info.w) {
      continue;  // already have an equal-or-wider shared symbol (bundle base)
    }
    if (info.reconciled()) {
      reconciled_ports.insert(std::string(name));
    }
    if (info.range) {
      ranged_ports.emplace(std::string(name), *info.range);
    }
    shared[name] = Val{mint_top_in(tm, info, std::string(name)), info.w, info.sgn};
  }
  disclose_reconciled();

  Phase_plan ind_ref_plan, ind_impl_plan;
  bool ind_use_plan = false;
  if (opts.phase_sched) {
    const auto* ind_forest = opts.clock_forest.empty() ? nullptr : &opts.clock_forest;
    const auto* ind_impl_forest = opts.clock_forest_impl.empty() ? ind_forest : &opts.clock_forest_impl;
    ind_ref_plan = plan_phases(ref, collapse_ptr, ind_forest, sub_lib);
    ind_impl_plan = plan_phases(impl, collapse_ptr, ind_impl_forest, sub_lib);
    if (livehd::debug::env<"LHD_LEC_PHASE_LOG">() != nullptr) {
      std::fprintf(stderr, "[LEC_PHASE] ref plan:  %s\n", ind_ref_plan.describe().c_str());
      std::fprintf(stderr, "[LEC_PHASE] impl plan: %s\n", ind_impl_plan.describe().c_str());
    }
    // `multi` designs take the PHASE-COMPOSED inductive step further down (one
    // assumed-equal state, four chained microsteps); everything else uses the
    // plan only for its canonicalized gate chains at P == 1 (microstep < 0).
    ind_use_plan = ind_ref_plan.needs_plan() || ind_impl_plan.needs_plan();
    if (ind_use_plan && (!ind_ref_plan.ok || !ind_impl_plan.ok)) {
      res.verdict = Verdict::Undecided;
      res.unsupported = true;
      res.detail += "; phase schedule refused: " + (ind_ref_plan.ok ? ind_impl_plan.error : ind_ref_plan.error);
      return res;
    }
    if (ind_use_plan) {
      if (auto clash = plan_root_clash(ind_ref_plan, ind_impl_plan); !clash.empty()) {
        res.verdict = Verdict::Undecided;
        res.unsupported = true;
        res.detail += "; phase schedule refused: " + clash;
        return res;
      }
    }
  }

  // Shared current-state symbols: one symbolic BV per corresponding flop, keyed
  // by its cross-design state key (source span preferred). Both encodings reuse
  // these, so the miter assumes equal current state and proves equal next state
  // + outputs (the M2 register-correspondence inductive step).
  auto add_flops = [&](hhds::Graph* g) {
    // grouped_hierarchy: a key->width map build (min-width wins by explicit
    // compare, not by visit order). Opaque at the collapse set — a collapsed
    // leaf's state is the box's one cut, not a set of internal flop cuts.
    for (auto node : g->grouped_hierarchy(collapse_gids_ptr).nodes()) {  // descend: cut flops at every level
      const auto nop = graph_util::type_op_of(node);
      // Under a phase schedule a LATCH is a state cut exactly like a flop, so it
      // needs its shared current-state symbol here too. Without it each side
      // mints its own free symbol and the inductive miter refutes two identical
      // designs the instant the latch holds (`en == 0` -> q_ref != q_impl).
      if (nop != Ntype_op::Flop && !(ind_use_plan && nop == Ntype_op::Latch)) {
        continue;
      }
      auto q = node.get_driver_pin(0);
      if (q.is_invalid()) {
        continue;
      }
      std::string key = eff(node.get_hier_name());  // hier correspondence key (matches encode())
      int w = gu::real_width(q);
      if (w == 0) {
        w = 1;
      }
      // Keep the NARROWER decl (min width across designs — the opposite of the
      // input rule above): the shared current-state symbol is the VALUE both
      // flops hold, and the wider side (cgen's spare-sign-bit reg) EXTENDS it
      // in seed_state per this sign. Sharing at the max instead leaves the
      // wide side's headroom bit FREE with no narrow-side counterpart — an
      // assumed current state the narrow design can never mirror, so the step
      // spuriously diverges wherever control reads the flop unmasked (see
      // tests/equiv/flop_init_headroom). The step's next-state comparison
      // fits both sides to the max width, so the proven invariant is exactly
      // wide' == extend(narrow') — a REAL width divergence still refutes.
      if (auto sit = ind_side[ind_side_ix].find(key); sit == ind_side[ind_side_ix].end() || w < sit->second) {
        ind_side[ind_side_ix][key] = w;  // min-wins, exactly like `shared` below
      }
      ind_raw[ind_side_ix].try_emplace(key, node.get_hier_name());
      if (auto lsb = node.base_node().attr(attrs::packed_lsb); ind_side_ix == 0 && lsb.has()) {
        ind_ref_lsb.emplace(key, lsb.get());
      }
      const auto reset = graph_util::get_driver_of_sink_name(node, "reset_pin");
      const auto initial = graph_util::get_driver_of_sink_name(node, "initial");
      if (nop == Ntype_op::Flop && (reset.is_invalid() || reset.is_known_false()) && initial.is_const()) {
        const auto value = graph_util::const_of(initial);
        Scalar_power_on init{{}, !graph_util::is_unsign(q)};
        for (int bit = 0; bit < w; ++bit) {
          init.bits.push_back(value.unknown_bit_test(bit) ? '?' : value.bit_test(bit) ? '1' : '0');
        }
        ind_power_on[ind_side_ix].try_emplace(key, std::move(init));
      }
      if (ind_side_ix == 1) {
        if (auto init = graph_util::get_driver_of_sink_name(node, "initial"); !init.is_invalid()) {
          // Two free '?' values are two values: never the same initial state.
          const bool stated = init.is_const() && !(impl_x_free && graph_util::const_of(init).has_unknowns());
          ind_impl_init_text[key] = stated ? graph_util::const_of(init).serialize() : "?" + key;
        }
      }
      if (ind_side_ix == 0) {
        if (auto init = graph_util::get_driver_of_sink_name(node, "initial"); !init.is_invalid()) {
          ind_ref_init_text[key] = init.is_const() ? graph_util::const_of(init).serialize() : "?" + key;
          auto& start = ind_ref_start[key];
          start.assign(static_cast<size_t>(std::max(w, gu::real_width(q))), 'x');
          if (init.is_const()) {
            const auto& c = graph_util::const_of(init);
            for (size_t i = 0; i < start.size(); ++i) {
              const int bit = static_cast<int>(i);
              start[i] = c.unknown_bit_test(bit) ? (opts.gold_x == "zero" ? '0' : '-') : c.bit_test(bit) ? '1' : '0';
            }
          }
        }
      }
      if (auto it = shared.find(key); it != shared.end() && it->second.width <= w) {
        continue;
      }
      bool sgn = !graph_util::is_unsign(q);
      cvc5::Term t = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(w)), key);
      shared[key] = Val{t, w, sgn};
    }
  };
  ind_side_ix = 0;
  add_flops(ref);
  ind_side_ix = 1;
  add_flops(impl);
  const auto ind_packed_scalar = infer_packed_scalar_bridges(ind_side[0], ind_side[1], impl_state_order, ind_raw[1], ind_ref_lsb, opts._state_projections);

  // ── bit-blasted state correspondence (see the twin in the BMC seeding) ─────
  // Synthesis can implement ONE N-bit register as N one-bit library DFF cells;
  // pass/abc names each mapped instance after its source register bit, so the
  // impl carries cuts `<reg>[0] .. <reg>[N-1]` of width 1 where the ref has a
  // single `<reg>` of width N. Disjoint key sets mean NOTHING corresponds: each
  // side mints its own free symbols and every cone reading the register diverges,
  // which is exactly the "inconclusive in milliseconds" post-synthesis LEC. Bind
  // the impl's bit i to bit i of the ref's one symbol.
  absl::flat_hash_map<std::string, std::vector<std::string>> ind_bitblast;  // ref key -> impl bit keys, LSB first
  absl::flat_hash_set<std::string> ind_sparse_bits;                         // bus-group keys of `ind_bitblast` with removed (empty) bits
  const auto ind_bus_groups = bus_bit_groups(ind_side[1], ind_side[0], ind_raw[1], ind_ref_lsb);
  for (const auto& [key, w] : ind_side[0]) {
    if (w < 1 || ind_side[1].count(key) != 0) {
      continue;
    }
    // An exact same-base retained-bit group (core/bus_name.hpp), if any.
    auto grp = ind_bus_groups.find(key);
    if (grp == ind_bus_groups.end()) {
      continue;
    }
    const auto& bits = grp->second;
    auto pit = shared.find(key);
    if (pit == shared.end()) {
      continue;
    }
    // The bit-blasted implementation has one cell per literal state bit. A
    // longer run is a different register that merely shares a prefix. Without
    // the exact bound, a ref `flag` (w=1) beside
    // unrelated impl flops `flag[0]`/`flag[1]` pairs, and `flag[1]` gets PINNED to a
    // constant in the induction hypothesis — narrowing it over states the design
    // really reaches, i.e. a false PROVEN.
    const int m = static_cast<int>(bits.size());
    if (m != w) {
      continue;
    }
    // Inserting bit keys can rehash shared: retain the parent value by copy.
    const Val parent = pit->second;
    const auto sign_op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(w - 1), static_cast<uint32_t>(w - 1)});
    for (size_t i = 0; i < bits.size(); ++i) {
      if (bits[i].empty()) {
        continue;
      }
      cvc5::Term t;
      if (static_cast<int>(i) < w) {
        const auto b = static_cast<uint32_t>(i);
        t = tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {b, b}), {parent.term});
      } else {
        t = parent.is_signed ? tm.mkTerm(sign_op, {parent.term}) : tm.mkBitVector(1, 0);
      }
      shared[bits[i]] = Val{t, 1, false};
    }
    if (std::any_of(bits.begin(), bits.end(), [](const std::string& b) { return b.empty(); })) {
      ind_sparse_bits.insert(key);
    }
    ind_bitblast.emplace(key, bits);
  }
  int ind_packed_scalar_applied = 0;
  for (const auto& bridge : ind_packed_scalar) {
    if (ind_bitblast.contains(bridge.wide_key)) {
      continue;
    }
    auto pit = shared.find(bridge.wide_key);
    if (pit == shared.end() || pit->second.width != bridge.total_width()) {
      continue;
    }
    bool available = true;
    for (const auto& bit : bridge.bit_keys) {
      if (ind_side[0].contains(bit)) {
        available = false;
        break;
      }
    }
    if (!available) {
      continue;
    }
    const Val parent = pit->second;
    int offset = 0;
    for (size_t i = 0; i < bridge.bit_keys.size(); ++i) {
      const int width = bridge.width_at(i);
      if (bridge.bit_keys[i].empty()) {
        offset += width;
        continue;
      }
      cvc5::Term t
          = tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(offset + width - 1), static_cast<uint32_t>(offset)}), {parent.term});
      shared[bridge.bit_keys[i]] = Val{t, width, false};
      offset += width;
    }
    ind_bitblast.emplace(bridge.wide_key, bridge.bit_keys);
    if (!bridge.structural_partition) {
      ++ind_packed_scalar_applied;
    }
  }
  // Check the power-on base of every initialized reference cut after the
  // sparse/packed correspondence is known. Missing, unobserved reference bits
  // remain free; only retained implementation storage is assumed equal.
  const auto initial_bit = [](const Scalar_power_on& value, size_t bit) {
    return bit < value.bits.size() ? value.bits[bit] : value.is_signed && !value.bits.empty() ? value.bits.back() : '0';
  };
  const auto initial_matches = [&](const Scalar_power_on& ref_init, size_t offset, const Scalar_power_on* impl_init, size_t width) {
    for (size_t bit = 0; bit < width; ++bit) {
      const char rb = initial_bit(ref_init, offset + bit);
      if (rb == '?' && opts.gold_x != "zero") {
        continue;  // a literal reference X permits any implementation value
      }
      if (impl_init == nullptr || initial_bit(*impl_init, bit) == '?' || initial_bit(*impl_init, bit) != (rb == '?' ? '0' : rb)) {
        return false;
      }
    }
    return true;
  };
  bool ind_power_on_base_shared = true;
  // Memories (key, entries) whose power-on contents their registers do not share. Encoding the step tells whether the reset
  // loads them, which makes that the base; until then they have none.
  std::vector<std::pair<std::string, int>> ind_unshared_mems;
  for (const auto& [key, value] : ind_power_on[0]) {
    bool compatible = false;
    if (const auto it = ind_power_on[1].find(key); it != ind_power_on[1].end()) {
      compatible = initial_matches(value, 0, &it->second, std::max(value.bits.size(), it->second.bits.size()));
    } else if (const auto bridge = ind_bitblast.find(key); bridge != ind_bitblast.end()) {
      compatible = true;
      size_t offset = 0;
      for (const auto& part : bridge->second) {
        const size_t width = part.empty() ? 1 : static_cast<size_t>(ind_side[1].at(part));
        if (!part.empty()) {
          const auto part_init = ind_power_on[1].find(part);
          compatible = compatible && initial_matches(value, offset, part_init == ind_power_on[1].end() ? nullptr : &part_init->second, width);
        }
        offset += width;
      }
    } else if (ind_side[1].contains(key)) {
      compatible = initial_matches(value, 0, nullptr, value.bits.size());
    } else {
      // A one-sided register is not a shared cut. The correspondence and
      // constant-state checks below must justify it, including its initial
      // contents, before an unbounded proof can close.
      continue;
    }
    if (!compatible) {
      ind_power_on_base_shared = false;
      res.detail += "; resetless initial contents lack a shared scalar base at " + key + " (BMC decides)";
    }
  }
  if (opts.gold_x == "zero") {
    for (const auto& [key, value] : ind_power_on[1]) {
      (void)value;
      if (ind_side[0].contains(key) && !ind_power_on[0].contains(key)) {
        ind_power_on_base_shared = false;
        res.detail += "; zero-filled reference and initialized scalar need a concrete base at " + key + " (BMC decides)";
      }
    }
  }
  auto gate_packed_scalar_step = [&]() {
    if (res.verdict == Verdict::Proven && (!ind_power_on_base_shared || !ind_unshared_mems.empty())) {
      res.verdict = Verdict::Undecided;
      res.detail += "; the inductive engine cannot check this functionality without a valid power-on base (BMC decides)";
      return;
    }
    if (res.verdict != Verdict::Proven || ind_packed_scalar_applied == 0) {
      return;
    }
    res.verdict = Verdict::Undecided;
    res.packed_scalar_step_proven = true;
    res.detail += "; packed/scalar transition relation is inductive; awaiting a reset-reachable base proof";
  };
  // One shared current-state symbol per STATEFUL collapsed leaf (the box's state
  // cut), corresponding on both designs: the inductive miter assumes it equal and
  // proves the box's next-state (UF) equal alongside the parent's.
  for (const auto& [bk, box] : state_boxes) {
    std::string state_key = std::string("\x01") + "leafstate:" + bk;
    shared[state_key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(box.state_w)), state_key), box.state_w, false};
  }

  // Shared current-state memory arrays (M4 cut): corresponding memories collapse
  // to one array symbol, so the step proves equal next-state contents + douts.
  Io_name_map<cvc5::Term> shared_mems = build_shared_mems("s_");

  // The BASE of that cut: one shared array says both memories START equal. A
  // reset reloads the contents through the transition the step already checks,
  // but power-on contents (`initial=` with no reset) are never re-established,
  // so two writable memories whose explicit power-on contents differ have no
  // inductive base and the step proves nothing about them. BMC seeds each
  // side's own contents at state[0] (see apply_memory_init) and decides. A ROM
  // is not affected (the encoder reads its contents directly). A one-sided
  // initializer follows the BMC policy: an initialized IMPLEMENTATION against
  // an uninitialized reference is a refinement (the reference's X is chosen
  // equal), but an initialized REFERENCE against an implementation with no
  // initializer has no base either -- the implementation's power-on contents
  // are arbitrary, so assuming them equal proved `initial mem[i] = 8'h5a`
  // against no initializer (a false PROVEN-full).
  {
    const auto ref_inits = collect_memory_inits(ref, true);
    const auto impl_inits = collect_memory_inits(impl, true);
    // Every writable impl memory (initialized or not), same filter as above.
    absl::flat_hash_set<std::string> impl_writable;
    for (auto node : impl->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
        continue;
      }
      const Mem_sig sig = read_mem_sig(node);
      if (sig.bits <= 0 || sig.size <= 0) {
        continue;
      }
      if (auto tpin = graph_util::get_driver_of_sink_name(node, "type"); tpin.is_const() && graph_util::const_of(tpin).to_just_i64() == 2) {
        continue;
      }
      if (sig.n_wr <= 0 && graph_util::get_driver_of_sink_name(node, "update").is_invalid()) {
        continue;
      }
      impl_writable.insert(mem_cut_key(impl, node));
    }
    // A reference '?' permits any value; an implementation '?' is 0, or any
    // value under formal.lec.impl_x=free.
    const auto contents_match = [&](const std::string& r, const std::string& i) {
      return std::ranges::equal(
          r, i, [&](char rb, char ib) { return (rb == '?' && opts.gold_x != "zero") || (!(ib == '?' && impl_x_free) && (rb == '1') == (ib == '1')); });
    };
    std::vector<std::string> diverged;
    for (const auto& [key, bin] : ref_inits) {
      if (!shared_mems.contains(key)) {
        continue;
      }
      if (auto it = impl_inits.find(key); it != impl_inits.end() ? !contents_match(bin, it->second) : impl_writable.contains(key)) {
        diverged.push_back(key);
      }
    }
    // A reference image the implementation memory does not load: defined
    // contents against arbitrary (or constant) ones, ROMs included -- an
    // image ROM reads the shared array too (collect_memory_images).
    for (const auto& key : ref_images_without_impl_image()) {
      if (shared_mems.contains(key)) {
        diverged.push_back(key);
      }
    }
    if (!diverged.empty()) {
      std::sort(diverged.begin(), diverged.end());
      res.verdict = Verdict::Undecided;
      res.detail += "; power-on contents differ (or only the reference has any) on memory ";
      for (size_t i = 0; i < diverged.size(); ++i) {
        res.detail += (i != 0 ? "," : "") + diverged[i];
      }
      res.detail += ", so the shared memory cut has no inductive base (BMC decides)";
      return res;
    }
  }

  // ── Memory <-> flop-bank correspondence bridge ────────────────────────────
  // A behavioral memory (one Memory cell / SMT array) on one side often appears
  // as a synthesized BANK of identically-shaped flops "<base>_0..<base>_{N-1}" on
  // the other — the register file is the canonical case (Pyrope lowers a dynamic
  // `reg regs:[32]u64` to a Memory; firtool flattens RegisterFile to 32 flops
  // `registers.regs_N`). The inductive flop-cut miter can't match a flop against an
  // array, so when one side has an unmatched Memory of size N and the other an
  // unmatched COMPLETE bank of N same-width flops, collapse the bank onto the
  // array: every flop_i shares select(A, i) as current state, and the post-cycle
  // miter compares flop_i's next state against select(A_next, i). `bridges` is
  // resolved here (current-state wiring) and consumed after encode (next-state).
  struct Bridge {
    std::string mem_key;                 // shared-array cut key
    int addr_w = 1;                      // index width
    int size = 0;                        // number of array entries
    int bits = 0;                        // array element width
    bool mem_in_impl = true;             // which design owns the Memory
    std::string wide_flop_key;           // nonempty: one packed size*bits flop instead of a bank
    std::vector<std::string> flop_keys;  // canon flop key per index 0..N-1 ("" for a bit-blasted entry)
    std::vector<int> flop_w;             // real width per index
    std::vector<bool> flop_sgn;
    // pass.abc memory=true bank (find_mem_entry_bank): per index, the one-bit
    // DFF-cell keys LSB first when that entry is bit-blasted; empty otherwise.
    std::vector<std::vector<std::string>> bit_keys;
  };
  std::vector<Bridge> bridges;
  {
    struct FlopRec {
      int w;
      bool sgn;
    };
    auto collect_flops = [&](hhds::Graph* g) {
      Io_name_map<FlopRec> out;
      // Use the same visible state as collect_mems and the encoder. Descending
      // into a proven box needlessly expands compact loops inside that box and
      // exposes flops that cannot participate in this obligation's bridge.
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) != Ntype_op::Flop) {
          continue;
        }
        auto q = node.get_driver_pin(0);
        if (q.is_invalid()) {
          continue;
        }
        int w = gu::real_width(q);
        if (w == 0) {
          w = 1;
        }
        out[eff(node.get_hier_name())] = FlopRec{w, !graph_util::is_unsign(q)};
      }
      return out;
    };
    struct MemRec {
      Mem_sig sig;
      std::string name;
    };
    auto collect_mems = [&](hhds::Graph* g) {
      Io_name_map<MemRec> out;
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
          continue;
        }
        Mem_sig sig = read_mem_sig(node);
        if (sig.bits <= 0 || sig.size <= 0) {
          continue;
        }
        out[mem_cut_key(g, node)] = MemRec{sig, eff(node.get_hier_name())};
      }
      return out;
    };
    auto ref_flops = collect_flops(ref);
    auto impl_flops = collect_flops(impl);
    auto ref_mems = collect_mems(ref);
    auto impl_mems = collect_mems(impl);

    // A packed SystemVerilog array may be one size*bits flop while the Pyrope
    // spelling is a Memory. Pair those by their exact canonical state name and
    // exact packed width. Width alone is not enough: a block commonly contains
    // several unrelated fields with the same aggregate width. Both names go
    // through memory_correspondence_name, so cgen's inline packed memory
    // register (`__lhdmem_h<hex>_e_data`) is the flop of the memory it encodes.
    absl::flat_hash_set<std::string> used_ref_mem, used_impl_mem;
    auto pair_wide_side = [&](const Io_name_map<FlopRec>& flop_side, const Io_name_map<FlopRec>& mem_side_flops, const Io_name_map<MemRec>& flop_side_mems,
                              const Io_name_map<MemRec>& mem_side_mems, bool mem_in_impl) {
      absl::flat_hash_map<std::string, int> flop_mem_name_count;
      for (const auto& [key, rec] : flop_side_mems) {
        if (!rec.name.empty()) {
          ++flop_mem_name_count[memory_correspondence_name(rec.name)];
        }
      }
      absl::flat_hash_map<std::string, int> mem_name_count;
      for (const auto& [key, rec] : mem_side_mems) {
        if (!rec.name.empty()) {
          ++mem_name_count[memory_correspondence_name(rec.name)];
        }
      }
      absl::flat_hash_set<std::string> mem_side_flop_names;
      for (const auto& [key, rec] : mem_side_flops) {
        mem_side_flop_names.insert(memory_correspondence_name(key));
      }
      absl::flat_hash_map<std::string, std::string> flop_by_name;  // correspondence name -> flop key ("" = ambiguous)
      for (const auto& [key, rec] : flop_side) {
        auto [it, inserted] = flop_by_name.try_emplace(memory_correspondence_name(key), key);
        if (!inserted) {
          it->second.clear();
        }
      }
      for (const auto& [mkey, mrec] : mem_side_mems) {
        const auto name = memory_correspondence_name(mrec.name);
        if (mrec.name.empty() || mem_name_count[name] != 1 || flop_mem_name_count[name] != 0 || mem_side_flop_names.contains(name)) {
          continue;
        }
        auto key = flop_by_name.find(name);
        if (key == flop_by_name.end() || key->second.empty()) {
          continue;
        }
        auto fit = flop_side.find(key->second);
        if (fit == flop_side.end() || fit->second.w != mrec.sig.size * mrec.sig.bits || !shared_mems.count(mkey)) {
          continue;
        }
        Bridge br;
        br.mem_key = mkey;
        br.addr_w = mrec.sig.addr_w;
        br.size = mrec.sig.size;
        br.bits = mrec.sig.bits;
        br.mem_in_impl = mem_in_impl;
        br.wide_flop_key = key->second;
        bridges.push_back(std::move(br));
        (mem_in_impl ? used_impl_mem : used_ref_mem).insert(mkey);
      }
    };
    pair_wide_side(ref_flops, impl_flops, ref_mems, impl_mems, /*mem_in_impl=*/true);   // ref wide flop <-> impl memory
    pair_wide_side(impl_flops, ref_flops, impl_mems, ref_mems, /*mem_in_impl=*/false);  // impl wide flop <-> ref memory

    // The pass.abc memory=true storage bank (find_mem_entry_bank): the Memory
    // `<mem>` on one side, per-entry flops `<mem>._mem[i]` or their one-bit DFF
    // cells `<mem>._mem[i][b]` on the other. Name-directed, so it claims the
    // memory BEFORE the suffix-shape detector below, whose `<base>_<idx>` split
    // sees each bit-blasted entry as its own N-bit "bank" and would pair a
    // 16x16 memory with the 16 cells of ONE entry (a wrong relation is only an
    // unprovable step, never a false proof, but it is the shape that matters
    // for every mapped netlist). Current state: flop_i / cell (i,b) := entry i
    // of the shared array (its bit b); next state: the per-cell twin in the
    // bridge miter below.
    auto pair_entry_bank_side = [&](const Io_name_map<FlopRec>& bank_flops, const Io_name_map<FlopRec>& mem_side_flops,
                                    const Io_name_map<MemRec>& bank_side_mems, const Io_name_map<MemRec>& mem_side_mems, bool mem_in_impl) {
      if (mem_side_mems.empty()) {
        return;
      }
      Io_name_map<int> bank_w, mem_w;
      for (const auto& [key, rec] : bank_flops) {
        bank_w.emplace(key, rec.w);
      }
      for (const auto& [key, rec] : mem_side_flops) {
        mem_w.emplace(key, rec.w);
      }
      const Mem_bank_index bank_index(bank_w, mem_w, opts._memory_projections, mem_in_impl);
      absl::flat_hash_map<std::string, int> name_count;
      for (const auto& [mkey, mrec] : mem_side_mems) {
        ++name_count[memory_correspondence_name(mrec.name)];
      }
      for (const auto& [mkey, mrec] : mem_side_mems) {
        auto& used = mem_in_impl ? used_impl_mem : used_ref_mem;
        if (used.count(mkey) || bank_side_mems.count(mkey) || !shared_mems.count(mkey) || mrec.name.empty()
            || name_count[memory_correspondence_name(mrec.name)] != 1) {
          continue;
        }
        auto bank = find_mem_entry_bank(mrec.name, mrec.sig, bank_index);
        if (!bank) {
          continue;
        }
        Bridge br;
        br.mem_key = mkey;
        br.addr_w = mrec.sig.addr_w;
        br.size = mrec.sig.size;
        br.bits = mrec.sig.bits;
        br.mem_in_impl = mem_in_impl;
        br.flop_keys = bank->entry_keys;
        br.bit_keys = bank->bit_keys;
        br.flop_w.assign(br.flop_keys.size(), mrec.sig.bits);
        br.flop_sgn.assign(br.flop_keys.size(), false);
        for (size_t i = 0; i < br.flop_keys.size(); ++i) {
          if (auto fit = bank_flops.find(br.flop_keys[i]); fit != bank_flops.end()) {
            br.flop_w[i] = fit->second.w;
            br.flop_sgn[i] = fit->second.sgn;
          }
        }
        bridges.push_back(std::move(br));
        used.insert(mkey);
        if (livehd::debug::env<"LHD_LEC_DUMP_FLOPS">() != nullptr) {
          std::fprintf(stderr, "[LEC_MEMBANK ind] memory '%s' (%dx%d) paired with its storage-flop bank (%s)\n", mrec.name.c_str(), mrec.sig.size,
                       mrec.sig.bits, bank->entry_keys[0].empty() ? "one-bit cells" : "whole entries");
        }
      }
    };
    pair_entry_bank_side(ref_flops, impl_flops, ref_mems, impl_mems, /*mem_in_impl=*/true);   // ref bank <-> impl memory
    pair_entry_bank_side(impl_flops, ref_flops, impl_mems, ref_mems, /*mem_in_impl=*/false);  // impl bank <-> ref memory

    // Banks among the flops that have NO counterpart on the other side: group keys
    // by stripping a trailing "_<idx>"; a base with a contiguous 0..N-1 of uniform
    // width is a bank candidate.
    auto detect_banks = [](const Io_name_map<FlopRec>& flops, const Io_name_map<FlopRec>& other) {
      struct Elt {
        std::string key;
        int w;
        bool sgn;
      };
      absl::flat_hash_map<std::string, absl::flat_hash_map<int, Elt>> by_base;
      // A base whose (base, lane) slot was claimed by two DIFFERENT flops is
      // not a bank at all: `q_1_x` and `q_x_1` both strip to base "q_x" lane 1,
      // and letting the second overwrite the first conflates two unrelated
      // flops into one lane. Drop such a base outright rather than guess.
      absl::flat_hash_set<std::string> ambiguous_base;
      for (const auto& [key, rec] : flops) {
        if (other.count(key)) {
          continue;  // already matches a flop on the other side -> not a bridge bank
        }
        // Generated array-of-struct flops place the lane before the field:
        // bank_0_bits_value_REG. Keep the field in the bank name, so separate
        // valid/data banks cannot be confused merely because their sizes match.
        for (size_t us = key.find('_'); us != std::string::npos; us = key.find('_', us + 1)) {
          const auto end = key.find('_', us + 1);
          const auto idx = key.substr(us + 1, end == std::string::npos ? end : end - us - 1);
          int lane = 0;
          const auto parsed = std::from_chars(idx.data(), idx.data() + idx.size(), lane);
          if (idx.empty() || parsed.ec != std::errc{} || parsed.ptr != idx.data() + idx.size() || lane < 0) {
            continue;
          }
          const auto base = key.substr(0, us) + (end == std::string::npos ? "" : key.substr(end));
          auto [it, ins] = by_base[base].try_emplace(lane, Elt{key, rec.w, rec.sgn});
          if (!ins && it->second.key != key) {
            ambiguous_base.insert(base);
          }
        }
        // A hand-written bank may glue the lane to its base (`t0`, `t1`). Such
        // a key never starts with `<base>_`, so pair_side treats it as an
        // interior index and pairs it only with the memory of the SAME name.
        if (const auto digits = key.find_last_not_of("0123456789");
            digits != std::string::npos && digits + 1 < key.size() && key[digits] != '_' && (key[digits + 1] != '0' || digits + 2 == key.size())) {
          int lane = 0;
          const auto idx = std::string_view(key).substr(digits + 1);
          const auto parsed = std::from_chars(idx.data(), idx.data() + idx.size(), lane);
          if (parsed.ec == std::errc{} && parsed.ptr == idx.data() + idx.size()) {
            const auto base = key.substr(0, digits + 1);
            auto [it, ins] = by_base[base].try_emplace(lane, Elt{key, rec.w, rec.sgn});
            if (!ins && it->second.key != key) {
              ambiguous_base.insert(base);
            }
          }
        }
      }
      struct Bank {
        std::string name;
        int n;
        int w;
        bool sgn;
        std::vector<std::string> keys;
      };
      std::vector<Bank> banks;
      for (auto& [base, elts] : by_base) {
        if (ambiguous_base.count(base)) {
          continue;
        }
        int n = static_cast<int>(elts.size());
        bool complete = n > 1;
        int w = elts.begin()->second.w;
        bool sgn = elts.begin()->second.sgn;
        for (int i = 0; i < n; ++i) {
          auto it = elts.find(i);
          if (it == elts.end() || it->second.w != w) {
            complete = false;
            break;
          }
        }
        if (!complete) {
          continue;
        }
        Bank b{base, n, w, sgn, {}};
        for (int i = 0; i < n; ++i) {
          b.keys.push_back(elts.at(i).key);
        }
        banks.push_back(std::move(b));
      }
      return banks;
    };

    // Pair a bank (one side) with an unmatched Memory of equal size on the other.
    auto pair_side = [&](const Io_name_map<FlopRec>& bank_flops, const Io_name_map<FlopRec>& other_flops, const Io_name_map<MemRec>& bank_mems,
                         const Io_name_map<MemRec>& mem_mems, bool mem_in_impl) {
      // Since a key is registered under EVERY numeric segment it carries, two
      // detected banks can share a flop (`bank_0_bits_1` is lane 0 of base
      // "bank_bits_1" and lane 1 of base "bank_0_bits"). Bridging the same flop
      // to two different arrays asserts contradictory state equalities, and an
      // over-constrained miter is vacuously UNSAT -- a FALSE PROVEN. One bridge
      // per flop.
      absl::flat_hash_set<std::string> bridged_flops;
      for (auto& b : detect_banks(bank_flops, other_flops)) {
        if (std::any_of(b.keys.begin(), b.keys.end(), [&](const auto& k) { return bridged_flops.count(k) != 0; })) {
          continue;
        }
        for (const auto& [mkey, mrec] : mem_mems) {
          if ((mem_in_impl ? used_impl_mem : used_ref_mem).count(mkey)) {
            continue;  // exact-name packed-flop bridge above owns this memory
          }
          if (bank_mems.count(mkey)) {
            continue;  // memory matches a memory on the bank side -> not a bridge
          }
          if (mrec.sig.size != b.n || mrec.sig.bits != b.w) {
            continue;
          }
          // An interior-index bank must identify its actual field. Preserve
          // the legacy suffix-index detector for ordinary scalar arrays.
          const bool interior_index = std::any_of(b.keys.begin(), b.keys.end(), [&](const auto& key) { return !key.starts_with(b.name + "_"); });
          if (interior_index && memory_correspondence_name(mrec.name) != memory_correspondence_name(b.name)) {
            continue;
          }
          if (!shared_mems.count(mkey)) {
            continue;
          }
          Bridge br;
          br.mem_key = mkey;
          br.addr_w = mrec.sig.addr_w;
          br.size = mrec.sig.size;
          br.bits = mrec.sig.bits;
          br.mem_in_impl = mem_in_impl;
          br.flop_keys = b.keys;
          br.flop_w.assign(b.keys.size(), b.w);
          br.flop_sgn.assign(b.keys.size(), b.sgn);
          bridges.push_back(std::move(br));
          (mem_in_impl ? used_impl_mem : used_ref_mem).insert(mkey);
          bridged_flops.insert(b.keys.begin(), b.keys.end());
          break;  // one bank -> one memory
        }
      }
    };
    pair_side(ref_flops, impl_flops, ref_mems, impl_mems, /*mem_in_impl=*/true);   // ref bank <-> impl memory
    pair_side(impl_flops, ref_flops, impl_mems, ref_mems, /*mem_in_impl=*/false);  // impl bank <-> ref memory

    // Wire each bank flop's CURRENT state to select(A, i) so the two designs start
    // the step from the same register-file contents.
    for (auto& br : bridges) {
      cvc5::Term A = shared_mems.at(br.mem_key);
      if (!br.wide_flop_key.empty()) {
        auto fit = shared.find(br.wide_flop_key);
        if (fit == shared.end() || fit->second.width != br.size * br.bits) {
          continue;
        }
        cvc5::Term arr = A;
        for (int i = 0; i < br.size; ++i) {
          auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>((i + 1) * br.bits - 1), static_cast<uint32_t>(i * br.bits)});
          arr = tm.mkTerm(cvc5::Kind::STORE,
                          {arr, tm.mkBitVector(static_cast<uint32_t>(br.addr_w), static_cast<uint64_t>(i)), tm.mkTerm(op, {fit->second.term})});
        }
        shared_mems[br.mem_key] = arr;
        continue;
      }
      // Materialize the finite memory from the bank's independent state
      // symbols. This is the same total correspondence as flop_i=SELECT(A,i),
      // but SELECT at a dynamic address can now simplify to the bank's mux.
      // Preserve the original array outside the represented address range.
      cvc5::Term bank_array = A;
      bool bank_complete = br.flop_keys.size() == static_cast<size_t>(br.size);
      for (size_t i = 0; i < br.flop_keys.size(); ++i) {
        cvc5::Term entry;
        if (i < br.bit_keys.size() && !br.bit_keys[i].empty()) {
          if (br.bit_keys[i].size() != static_cast<size_t>(br.bits)) {
            bank_complete = false;
            break;
          }
          for (size_t b = br.bit_keys[i].size(); b-- > 0;) {
            const auto it = shared.find(br.bit_keys[i][b]);
            if (it == shared.end() || it->second.width != 1) {
              bank_complete = false;
              break;
            }
            entry = entry.isNull() ? it->second.term : tm.mkTerm(cvc5::Kind::BITVECTOR_CONCAT, {entry, it->second.term});
          }
        } else {
          const auto it = shared.find(br.flop_keys[i]);
          if (it == shared.end() || it->second.width != br.bits) {
            bank_complete = false;
            break;
          }
          entry = it->second.term;
        }
        if (!bank_complete) {
          break;
        }
        bank_array = tm.mkTerm(cvc5::Kind::STORE, {bank_array, tm.mkBitVector(static_cast<uint32_t>(br.addr_w), i), entry});
      }
      if (bank_complete) {
        shared_mems[br.mem_key] = bank_array;
        A = bank_array;
      }
      for (size_t i = 0; i < br.flop_keys.size(); ++i) {
        cvc5::Term sel = select_const_index(tm, A, tm.mkBitVector(static_cast<uint32_t>(br.addr_w), static_cast<uint64_t>(i)));
        if (i < br.bit_keys.size() && !br.bit_keys[i].empty()) {
          // bit-blasted entry: cell b holds bit b of the entry
          for (size_t b = 0; b < br.bit_keys[i].size(); ++b) {
            auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(b), static_cast<uint32_t>(b)});
            shared[br.bit_keys[i][b]] = Val{tm.mkTerm(op, {sel}), 1, false};
          }
          continue;
        }
        Val cur = Val{fit_to(tm, Val{sel, br.bits, false}, br.flop_w[i]), br.flop_w[i], br.flop_sgn[i]};
        shared[br.flop_keys[i]] = cur;
      }
    }
  }

  // A register tied to a memory shares its base too: the power-on contents that the two state have to agree, as those of two
  // memories do above.
  if (!bridges.empty()) {
    const std::array<Io_name_map<std::string>, 2> mem_inits{collect_memory_inits(ref, true), collect_memory_inits(impl, true)};
    std::array<absl::flat_hash_set<std::string>, 2> reset_mems;
    for (size_t side = 0; side < 2; ++side) {
      hhds::Graph* g = side == 0 ? ref : impl;
      for (auto node : g->occurrences(collapse_gids_ptr).nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) == Ntype_op::Memory && !graph_util::get_driver_of_sink_name(node, "reset").is_invalid()) {
          reset_mems[side].insert(mem_cut_key(g, node));
        }
      }
    }
    for (const auto& br : bridges) {
      const size_t mem_side = br.mem_in_impl ? 1 : 0;
      // Per side, bit 0 of entry 0 first; '-' = nothing stated, 'r' = `initial` is a reset value, which the step checks.
      std::array<std::string, 2> stated;
      const auto add_register = [&](const std::string& key, int width) {
        const auto it = ind_power_on[1 - mem_side].find(key);
        const auto& texts = mem_side == 1 ? ind_ref_init_text : ind_impl_init_text;
        const char none = texts.contains(key) ? 'r' : '-';
        for (size_t bit = 0; bit < static_cast<size_t>(width); ++bit) {
          stated[1 - mem_side].push_back(it == ind_power_on[1 - mem_side].end() ? none : initial_bit(it->second, bit));
        }
      };
      if (!br.wide_flop_key.empty()) {
        add_register(br.wide_flop_key, br.size * br.bits);
      }
      for (size_t i = 0; i < br.flop_keys.size(); ++i) {
        if (i < br.bit_keys.size() && !br.bit_keys[i].empty()) {
          for (const auto& cell : br.bit_keys[i]) {
            add_register(cell, 1);
          }
        } else {
          add_register(br.flop_keys[i], br.bits);
        }
      }
      if (reset_mems[mem_side].contains(br.mem_key)) {
        stated[mem_side].assign(stated[1 - mem_side].size(), 'r');
      } else if (const auto it = mem_inits[mem_side].find(br.mem_key); it != mem_inits[mem_side].end()) {
        stated[mem_side].assign(it->second.rbegin(), it->second.rend());
      }
      stated[mem_side].resize(stated[1 - mem_side].size(), '-');
      const bool agree = std::ranges::equal(stated[0], stated[1], [&](char rb, char ib) {
        if (rb == 'r' || ib == 'r') {
          return true;
        }
        if (rb == '-' || (rb == '?' && opts.gold_x != "zero")) {
          return rb != '-' || opts.gold_x != "zero" || ib == '-';
        }
        return ib != '-' && !(ib == '?' && impl_x_free) && (rb == '1') == (ib == '1');
      });
      if (!agree) {
        ind_unshared_mems.emplace_back(br.mem_key, br.size);
      }
    }
  }

  // ── State the correspondence bridges TIED across the two sides ────────────
  // Every bridge above -- the bit-blast regroup (`r` <-> `r[i]`, or a one-bit
  // `r` <-> the read-back cell state `r.<seg>`, core/bus_name.hpp), a
  // packed/scalar split, a memory <-> flop-bank pairing -- is a NAME- or
  // SHAPE-directed guess that binds one side's CURRENT state to the other's.
  // A guess is sound only as the hypothesis of an induction whose step then
  // proves the tied NEXT states equal again. So a tied key is never "one-sided
  // internal state": that excuse (internal_state_only) holds only for state
  // whose current value is a FREE symbol no common obligation constrains, and a
  // tied key's current value IS the other side's. A tied key whose next state
  // was not compared must keep the verdict open. Excusing it assumed
  // `g == g.l`, compared the outputs that read them (equal by construction),
  // never re-checked `g' == g.l'`, and PROVED a ref latch `g = ~d` against an
  // impl latch `g.l = d`.
  absl::flat_hash_set<std::string> ind_tied_state;  // display spelling: "nxt:<key>" / "mem:<key>"
  for (const auto& [pkey, bits] : ind_bitblast) {
    ind_tied_state.insert("nxt:" + display_name(pkey));
    for (const auto& b : bits) {
      if (!b.empty()) {
        ind_tied_state.insert("nxt:" + display_name(b));
      }
    }
  }
  for (const auto& br : bridges) {
    ind_tied_state.insert("mem:" + display_name(br.mem_key));
    if (!br.wide_flop_key.empty()) {
      ind_tied_state.insert("nxt:" + display_name(br.wide_flop_key));
    }
    for (const auto& k : br.flop_keys) {
      if (!k.empty()) {
        ind_tied_state.insert("nxt:" + display_name(k));
      }
    }
    for (const auto& entry : br.bit_keys) {
      for (const auto& k : entry) {
        ind_tied_state.insert("nxt:" + display_name(k));
      }
    }
  }
  auto one_sided_unobservable = [&](const auto& uref, const auto& uimpl) {
    if (!internal_state_only(uref, uimpl)) {
      return false;
    }
    auto tied = [&](const std::string& n) { return ind_tied_state.contains(n); };
    return std::none_of(uref.begin(), uref.end(), tied) && std::none_of(uimpl.begin(), uimpl.end(), tied);
  };
  // The impl's per-bit next states of one bit-blast bridge concatenated MSB
  // first -- the value to compare against the ref's one next state -- or
  // nullopt unless every bit is present at the width its shared symbol has.
  // `impl_next(key)` returns the impl's next state for `key`, or nullptr.
  // Empty slots use the reference next-state bit on both sides, so eliminated
  // bits are never constrained by the correspondence hypothesis or its step --
  // except the slots `held` gives a value ('0' or '1'): the hypothesis held
  // those reference bits at it, so the implementation's side of the compare is
  // that constant and the step re-proves that the reference keeps them there.
  auto concat_bit_next
      = [&](const std::vector<std::string>& bits, const auto& impl_next, const Val& reference, const std::string* held = nullptr) -> std::optional<Val> {
    std::vector<cvc5::Term> bt;
    int total_width = 0;
    for (size_t i = bits.size(); i-- > 0;) {
      if (bits[i].empty()) {
        if (i >= static_cast<size_t>(reference.width)) {
          return std::nullopt;
        }
        const auto b = static_cast<uint32_t>(i);
        if (held != nullptr && i < held->size() && (*held)[i] != '-') {
          bt.push_back(tm.mkBitVector(1, (*held)[i] == '1' ? 1 : 0));
        } else {
          bt.push_back(tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {b, b}), {reference.term}));
        }
        ++total_width;
        continue;
      }
      const Val* v = impl_next(bits[i]);
      auto sit = shared.find(bits[i]);
      if (v == nullptr || sit == shared.end() || v->width != sit->second.width) {
        return std::nullopt;
      }
      bt.push_back(v->term);
      total_width += v->width;
    }
    if (bt.empty()) {
      return std::nullopt;
    }
    cvc5::Term cat = bt.front();
    for (size_t i = 1; i < bt.size(); ++i) {
      cat = tm.mkTerm(cvc5::Kind::BITVECTOR_CONCAT, {cat, bt[i]});
    }
    return Val{cat, total_width, false};
  };

  // ── PHASE-SCHEDULED INDUCTIVE STEP ─────────────────
  // The ordinary single-step miter below assumes one step = one source period,
  // which is exactly what a phase schedule denies: a latch closes, and a negedge
  // endpoint commits, INSIDE the step it would collapse.
  //
  // So compose the period instead of collapsing it: from one assumed-equal
  // current state, chain the FOUR microsteps on each side and compare (a) the
  // externally observable outputs at the two observation microsteps and (b) the
  // state and memory contents at the end of the period. UNSAT is a genuine
  // unbounded inductive proof of the period transition.
  //
  // Why this must exist rather than deferring to BMC: a bounded BMC pass is
  // SUPPRESSED whenever the state correspondence rests on a speculative tier-2
  // pair (a shared s0 could mask a bounded CEX), and a latch that the two
  // front-ends name differently -- `reg l` vs the writer's `reg q` -- is exactly
  // that case. Only an unbounded, self-certifying inductive relation is accepted
  // there, so without this every such pair degrades to UNKNOWN.
  //
  // SAT is NOT a disproof (the assumed-equal state may be unreachable), so it
  // reports Unknown and leaves the refutation to BMC-from-reset.
  if (ind_use_plan && (ind_ref_plan.multi || ind_impl_plan.multi)) {
    Encoder penc(tm);
    penc.set_undef_const_free(impl_x_free);
    penc.set_encode_deadline(query_deadline);
    penc.set_sub_lib(sub_lib);
    penc.set_name_alias(&name_alias);
    penc.set_collapse_defs(collapse_ptr);
    penc.set_ignore_memory(&opts.ignore_memory);
    penc.set_unobserved_outputs(&opts.unobserved_outputs);
    penc.set_release_unknown(opts.release_unknown);
    penc.set_valid_outputs(&opts.valid_outputs);
    penc.set_state_boxes(state_boxes_ptr);
    penc.set_comb_boxes(comb_boxes_ptr);
    penc.set_force_multi_clock(force_multi_clock);
    penc.set_shared_bbox(&shared_bbox);
    penc.set_box_dead_inputs(&box_dead_inputs);
    penc.set_emit_props(opts.design_assumes);

    // Two independent input snapshots per period (microsteps 0-1 share the
    // first, 2-3 the second), shared between REF and IMPL so the miter never
    // gets to pick different stimulus for the two designs.
    // Same ACTIVE-MICROSTEP list as the BMC unroll: a latch-close microstep only
    // exists when a CLOCK-ROLE latch closes there.
    std::vector<int> psteps;
    {
      const bool need_cl = ind_ref_plan.n_latch_low > 0 || ind_impl_plan.n_latch_low > 0 || ind_ref_plan.n_guard_low > 0 || ind_impl_plan.n_guard_low > 0;
      const bool need_ch = ind_ref_plan.n_latch_high > 0 || ind_impl_plan.n_latch_high > 0 || ind_ref_plan.n_guard_high > 0 || ind_impl_plan.n_guard_high > 0;
      if (need_cl) {
        psteps.push_back(static_cast<int>(Phase::Close_low));
      }
      psteps.push_back(static_cast<int>(Phase::Rise));
      if (need_ch) {
        psteps.push_back(static_cast<int>(Phase::Close_high));
      }
      psteps.push_back(static_cast<int>(Phase::Fall));
    }
    size_t pobs_b = 0;
    for (size_t k = 0; k < psteps.size(); ++k) {
      if (psteps[k] > static_cast<int>(Phase::Rise)) {
        pobs_b = k;
        break;
      }
    }

    // Strong, compositional accelerator: prove that EACH scheduled microstep
    // preserves equal state from an arbitrary equal phase-boundary state. This
    // implies the composed-period theorem below by induction, while keeping a
    // wide datapath out of a four-deep transition expression. It is deliberately
    // best-effort: any SAT/UNKNOWN step falls back to the ordinary composed
    // proof, because a per-phase invariant can be stronger than necessary.
    if (!opts.design_assumes && shared_mems.empty()) {
      bool step_proven = true;
      int step_checks = 0;
      for (size_t si = 0; si < psteps.size() && step_proven; ++si) {
        solver.push();
        const int ms = psteps[si];

        penc.set_x_dontcare(opts.gold_x != "zero");
        penc.set_box_keys(&ref_box_keys);
        penc.set_mem_keys(&ref_mem_cut_keys);
        penc.set_phase_plan(&ind_ref_plan, ms);
        Encoded sre = penc.encode(ref, &shared, "psr" + std::to_string(si) + "_", &shared_mems);
        penc.set_x_dontcare(false);
        penc.set_box_keys(&impl_box_keys);
        penc.set_mem_keys(&impl_mem_cut_keys);
        penc.set_phase_plan(&ind_impl_plan, ms);
        penc.set_undef_read_free(true);
        Encoded sie = penc.encode(impl, &shared, "psi" + std::to_string(si) + "_", &shared_mems);
        penc.set_undef_read_free(false);
        if (!sre.ok || !sie.ok) {
          solver.pop();
          if (sre.budget_exhausted || sie.budget_exhausted) {
            res.verdict = Verdict::Undecided;
            res.budget_killed = true;
            res.detail += "; " + (sre.budget_exhausted ? sre.error : sie.error);
            return res;
          }
          step_proven = false;
          break;
        }
        for (const auto& [l, r] : sre.equalities) {
          solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
        }
        for (const auto& [l, r] : sie.equalities) {
          solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
        }

        Io_name_map<Val> rnxt, inxt, robs, iobs;
        auto split_outputs = [&](const Encoded& e, Io_name_map<Val>& nxt, Io_name_map<Val>& obs) {
          for (const auto& [nm, v] : e.outputs) {
            if (nm.rfind("\x01nxt:", 0) == 0) {
              nxt[nm.substr(5)] = v;
            } else if ((si == 0 || si == pobs_b) && (nm.empty() || (nm[0] != '\x03' && nm[0] != '\x04'))) {
              obs[nm] = v;
            }
          }
        };
        split_outputs(sre, rnxt, robs);
        split_outputs(sie, inxt, iobs);
        // Bit-blasted register: compare the impl's bits, concatenated, against
        // the ref's one next state (the twin of the ordinary step's fold). A
        // bridge that cannot fold leaves both keys unmatched: `complete` below
        // then fails the accelerator, which is the safe direction.
        for (const auto& [pkey, bits] : ind_bitblast) {
          auto rit = rnxt.find(pkey);
          if (rit == rnxt.end() || inxt.contains(pkey)) {
            continue;
          }
          auto cat = concat_bit_next(
              bits,
              [&](const std::string& b) -> const Val* {
                auto it = inxt.find(b);
                return it == inxt.end() ? nullptr : &it->second;
              },
              rit->second);
          if (!cat || cat->width != rit->second.width) {
            continue;
          }
          for (const auto& b : bits) {
            inxt.erase(b);
          }
          inxt[pkey] = *cat;
        }

        struct Step_diff {
          std::string label;
          cvc5::Term term;
        };
        std::vector<Step_diff> step_diffs;
        bool complete = rnxt.size() == inxt.size() && robs.size() == iobs.size();
        auto add_step_map = [&](std::string_view kind, const Io_name_map<Val>& a, const Io_name_map<Val>& b, bool skip_bbox) {
          for (const auto& [nm, av] : a) {
            auto bi = b.find(nm);
            if (bi == b.end()) {
              complete = false;
              continue;
            }
            if (skip_bbox
                && nm.find("\x02"
                           "bbox:")
                       != std::string::npos) {
              continue;
            }
            const int w = std::max(av.width, bi->second.width);
            cvc5::Term at = fit_to(tm, av, w);
            cvc5::Term bt = fit_to(tm, bi->second, w);
            if (cvc5::Term u = fit_x_mask_to(tm, av, w); !u.isNull()) {
              const auto keep = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {u});
              at = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {at, keep});
              bt = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {bt, keep});
            }
            // Holds and already-paired box wiring commonly share the exact
            // term. Do not spend one solver call per bit proving a syntactic
            // identity; wide idle state dominated the Minion divider budget.
            if (at == bt) {
              continue;
            }
            for (int bit = 0; bit < w; ++bit) {
              const std::string label = std::string(kind) + ":" + nm + (w == 1 ? "" : ("[" + std::to_string(bit) + "]"));
              if (w == 1) {
                step_diffs.push_back({label, tm.mkTerm(cvc5::Kind::DISTINCT, {at, bt})});
              } else {
                const auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(bit), static_cast<uint32_t>(bit)});
                step_diffs.push_back({label, tm.mkTerm(cvc5::Kind::DISTINCT, {tm.mkTerm(op, {at}), tm.mkTerm(op, {bt})})});
              }
            }
          }
        };
        add_step_map("state", rnxt, inxt, false);
        add_step_map("output", robs, iobs, true);
        if (!complete || step_diffs.empty()) {
          solver.pop();
          step_proven = false;
          break;
        }
        // Most phase-local obligations are pure bit-vector cones. Let ABC
        // discharge those in one batch before asking cvc5 one bit at a time;
        // a SAT/unsupported ABC result is only a failure to subtract and is
        // still checked with all encoder equalities active in cvc5 below.
        std::vector<cvc5::Term> step_terms;
        step_terms.reserve(step_diffs.size());
        for (const auto& d : step_diffs) {
          step_terms.push_back(d.term);
        }
        std::vector<Cone_stats> step_stats;
        std::vector<Cone_verdict> step_verdicts(step_diffs.size(), Cone_verdict::Unknown);
        if (lec_cones_try(opts.cones)) {
          step_verdicts = abc_prove_unsat_batch(step_terms, opts.conelimit, batch_budget_left(), &step_stats);
        }
        for (size_t di = 0; di < step_diffs.size(); ++di) {
          const auto& d = step_diffs[di];
          if (step_verdicts[di] == Cone_verdict::Proven) {
            ++step_checks;
            continue;
          }
          solver.push();
          solver.assertFormula(d.term);
          const auto sr = solve_check();
          solver.pop();
          if (!sr.isUnsat() && livehd::debug::env<"LHD_LEC_PHASE_STEP_LOG">() != nullptr) {
            std::fprintf(stderr, "[LEC_PHASE_STEP] ms=%d cut=%d/%zu %s %s\n", ms, step_checks + 1, step_diffs.size(), d.label.c_str(),
                         sr.isUnsat() ? "equal" : (sr.isSat() ? "DIFF" : "undecided"));
          }
          if (!sr.isUnsat()) {
            step_proven = false;
            break;
          }
          ++step_checks;
        }
        solver.pop();
      }
      if (step_proven && step_checks > 0) {
        res.verdict = Verdict::Proven;
        res.engine = "ind";
        res.detail = "solver=cvc5 (phase-step induction: " + std::to_string(psteps.size()) + " microsteps, " + std::to_string(step_checks)
                     + " compare points; each scheduled transition preserves equal state); ref[" + ind_ref_plan.describe() + "]";
        disclose_reconciled();  // this arm ASSIGNS res.detail, so re-append the note
        gate_packed_scalar_step();
        return res;
      }
    }

    std::array<Io_name_map<Val>, 2> half_ins;
    half_ins[0] = shared;  // inputs + the assumed-equal current state
    half_ins[1] = shared;
    for (auto& [nm, v] : half_ins[1]) {
      if (nm.empty() || (nm[0] != '\x01' && shared.count(nm) > 0)) {
        // Only PRIMARY INPUTS get a second snapshot; state entries stay the
        // assumed-equal symbols (they are threaded, not re-drawn).
      }
    }
    {
      // Rebuild half 1's primary-input symbols (state keys are left alone).
      absl::flat_hash_set<std::string> state_keys;
      for (auto* g : {ref, impl}) {
        // Opaque at the collapse set, exactly like add_flops above: a key that
        // only exists inside a collapsed box is not a state key here either.
        for (auto node : g->grouped_hierarchy(collapse_gids_ptr).nodes()) {
          const auto nop = graph_util::type_op_of(node);
          if (nop != Ntype_op::Flop && nop != Ntype_op::Latch) {
            continue;
          }
          state_keys.insert(eff(node.get_hier_name()));
        }
      }
      for (auto& [nm, v] : half_ins[1]) {
        if (state_keys.count(nm) > 0 || (!nm.empty() && nm[0] == '\x01')) {
          continue;
        }
        // Re-mint through the SAME carrier shape the port was seeded with. A
        // flat mkConst here would hand half 1 a free symbol whose spare sign
        // bit is unconstrained, reinstating the false REFUTED for exactly the
        // ports Top_in reconciled -- in the half a reader is least likely to
        // look at.
        if (auto it = top_ins.find(nm); it != top_ins.end() && it->second.w == v.width) {
          v = Val{mint_top_in(tm, it->second, "h1_" + nm), v.width, v.is_signed};
          continue;
        }
        v = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "h1_" + nm), v.width, v.is_signed};
      }
    }

    int puid = 0;  // unique suffix for the per-microstep fresh state vars
    struct Side {
      Io_name_map<Val> state;
      Io_name_map<cvc5::Term> mem;
      Io_name_map<Val> reads;
      Io_name_map<Val> obs;  // "<ms>\x1f<port>" -> value at an observation microstep
      // Keys this side actually EMITTED a next-state for. `state` is seeded from
      // the union `shared` map (both designs' keys), so a key only the OTHER side
      // owns sits there untouched at its power-on symbol -- comparing that
      // against the owner's computed next-state is a guaranteed spurious diff.
      // The two sets' symmetric difference is the real correspondence gap.
      absl::flat_hash_set<std::string> emitted;
    };
    auto run_side = [&](hhds::Graph* g, const Phase_plan& plan, const Io_name_map<std::string>* bkeys, bool x_dc, std::string_view pfx, Side& out,
                        std::string& err) -> bool {
      out.state = shared;
      out.mem = shared_mems;
      for (size_t si = 0; si < psteps.size(); ++si) {
        const int ms = psteps[si];
        Io_name_map<Val> sh = half_ins[si < pobs_b ? 0 : 1];
        for (const auto& [k, v] : out.state) {
          sh[k] = v;  // state committed by the earlier microsteps of THIS period
        }
        penc.set_x_dontcare(x_dc);
        penc.set_undef_read_free(g == impl);
        penc.set_box_keys(bkeys);
        penc.set_mem_keys(g == ref ? &ref_mem_cut_keys : &impl_mem_cut_keys);
        penc.set_phase_plan(&plan, ms);
        Encoded e = penc.encode(g, &sh, std::string(pfx) + "m" + std::to_string(si) + "_", &out.mem, &out.reads);
        penc.set_x_dontcare(false);
        penc.set_undef_read_free(false);
        if (!e.ok) {
          err = e.error;
          return false;
        }
        for (const auto& [l, r] : e.equalities) {
          solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
        }
        if (opts.design_assumes) {
          assert_design_assumptions(tm, solver, e);
        }
        Io_name_map<Val> nxt;
        for (const auto& [nm, v] : e.outputs) {
          if (nm.rfind("\x01nxt:", 0) == 0) {
            nxt[nm.substr(5)] = v;
            continue;
          }
          if (!nm.empty() && (nm[0] == '\x03' || nm[0] == '\x04')) {
            continue;  // env-gated debug tap / property
          }
          if (si == 0 || si == pobs_b) {
            out.obs[std::to_string(si) + "\x1f" + nm] = v;
          }
        }
        // Keep each microstep's terms SHALLOW: pin the next state to a fresh
        // symbol, exactly as the BMC unroll does (substituting the term instead
        // re-nests the whole transition and overflows cvc5's recursive walk).
        for (auto& [k, v] : nxt) {
          cvc5::Term sv = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "ps" + std::to_string(puid++));
          solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {sv, v.term}));
          Val nv{sv, v.width, v.is_signed};
          nv.x_mask = v.x_mask;
          out.state[k] = nv;
          out.emitted.insert(k);
        }
        out.mem = e.next_mem;
        out.reads = e.next_read;
      }
      return true;
    };

    Side rs, is;
    std::string perr;
    if (!run_side(ref, ind_ref_plan, &ref_box_keys, opts.gold_x != "zero", "pr_", rs, perr)) {
      res.verdict = Verdict::Undecided;
      res.detail += "; phase-inductive ref encode failed: " + perr;
      return res;
    }
    if (!run_side(impl, ind_impl_plan, &impl_box_keys, false, "pi_", is, perr)) {
      res.verdict = Verdict::Undecided;
      res.detail += "; phase-inductive impl encode failed: " + perr;
      return res;
    }
    // Bit-blasted register: the ref's one end-of-period state against the
    // impl's bits, concatenated (the twin of the ordinary step's fold). The
    // bridge TIED their current states, so without this compare the period
    // never re-checked the tie and the keys would reach the one-sided excuse.
    for (const auto& [pkey, bits] : ind_bitblast) {
      if (!rs.emitted.contains(pkey) || is.emitted.contains(pkey)) {
        continue;
      }
      auto cat = concat_bit_next(
          bits,
          [&](const std::string& b) -> const Val* {
            auto it = is.state.find(b);
            return is.emitted.contains(b) && it != is.state.end() ? &it->second : nullptr;
          },
          rs.state.at(pkey));
      if (!cat || cat->width != rs.state.at(pkey).width) {
        continue;  // left unmatched AND tied: one_sided_unobservable keeps the verdict open
      }
      for (const auto& b : bits) {
        is.emitted.erase(b);
      }
      is.state[pkey] = *cat;
      is.emitted.insert(pkey);
    }

    // Correspondence completeness gates the verdict exactly as everywhere else:
    // a compare point present on one side only means the two designs did not
    // expose the same obligation set.
    std::set<std::string> only_ref, only_impl;
    cvc5::Term pbad;
    int pchecks = 0;
    std::vector<std::pair<std::string, cvc5::Term>> pdiffs;  // labelled, for LHD_LEC_PHASE_LOG
    std::string plabel;
    auto add_diff = [&](const Val& a, const Val& b) {
      const int w = std::max(a.width, b.width);
      cvc5::Term ra = fit_to(tm, a, w);
      cvc5::Term ib = fit_to(tm, b, w);
      if (cvc5::Term u = fit_x_mask_to(tm, a, w); !u.isNull()) {
        cvc5::Term keep = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {u});
        ra = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {ra, keep});
        ib = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {ib, keep});
      }
      cvc5::Term d = tm.mkTerm(cvc5::Kind::DISTINCT, {ra, ib});
      pbad = pbad.isNull() ? d : tm.mkTerm(cvc5::Kind::OR, {pbad, d});
      pdiffs.emplace_back(plabel, d);
      ++pchecks;
    };
    for (const auto& [k, v] : rs.obs) {
      auto it = is.obs.find(k);
      if (it == is.obs.end()) {
        only_ref.insert(display_name(k.substr(k.find('\x1f') + 1)));
        continue;
      }
      if (k.find("\x02"
                 "bbox:")
          != std::string::npos) {
        continue;  // two-sided presence marker: a constant on both sides
      }
      plabel = "out@ms" + k.substr(0, k.find('\x1f')) + ":" + display_name(k.substr(k.find('\x1f') + 1));
      add_diff(v, it->second);
    }
    for (const auto& [k, v] : is.obs) {
      if (rs.obs.count(k) == 0) {
        only_impl.insert(display_name(k.substr(k.find('\x1f') + 1)));
      }
    }
    for (const auto& k : rs.emitted) {
      if (is.emitted.count(k) == 0) {
        only_ref.insert("nxt:" + display_name(k));
        continue;
      }
      plabel = "nxt:" + display_name(k);
      add_diff(rs.state.at(k), is.state.at(k));
    }
    for (const auto& k : is.emitted) {
      if (rs.emitted.count(k) == 0) {
        only_impl.insert("nxt:" + display_name(k));
      }
    }
    for (const auto& [k, m] : rs.mem) {
      auto it = is.mem.find(k);
      if (it == is.mem.end()) {
        only_ref.insert("mem:" + display_name(k));
        continue;
      }
      cvc5::Term d = tm.mkTerm(cvc5::Kind::DISTINCT, {m, it->second});
      pbad = pbad.isNull() ? d : tm.mkTerm(cvc5::Kind::OR, {pbad, d});
      pdiffs.emplace_back("mem:" + display_name(k), d);
      ++pchecks;
    }
    for (const auto& [k, m] : is.mem) {
      if (rs.mem.count(k) == 0) {
        only_impl.insert("mem:" + display_name(k));
      }
    }
    res.unmatched_ref.assign(only_ref.begin(), only_ref.end());
    res.unmatched_impl.assign(only_impl.begin(), only_impl.end());
    res.engine = "ind";
    res.detail = "solver=cvc5 (phase-inductive: one composed source period, " + std::to_string(psteps.size()) + " microsteps; " + std::to_string(pchecks)
                 + " compare points); ref[" + ind_ref_plan.describe() + "]";
    disclose_reconciled();  // this arm ASSIGNS res.detail, so re-append the note
    // `checked_steps` / `output_checks` stay 0 exactly as the ordinary inductive
    // engine leaves them: they are the BOUNDED-BMC accounting, and a nonzero
    // `output_checks` on a Proven verdict is what the tier-2 discipline reads as
    // "this proof is only bounded" and suppresses. This proof is UNBOUNDED --
    // one composed period from an arbitrary equal state -- so it must not carry
    // that marker. Vacuity is caught by `nothing_compared` below instead.
    if (pchecks == 0) {
      // Nothing was compared: an empty miter is VACUOUS, never a pass.
      res.verdict = Verdict::Undecided;
      res.nothing_compared = true;
      res.detail += "; no compare points";
      return res;
    }
    const bool phase_dead_state_only = one_sided_unobservable(only_ref, only_impl);
    if ((!only_ref.empty() || !only_impl.empty()) && !phase_dead_state_only) {
      res.verdict = Verdict::Undecided;
      res.detail  += "; incomplete correspondence (the inductive engine cannot check this functionality without a "
                     "complete state correspondence; bmc from reset can)";
      return res;
    }
    if (opts.design_assumes) {
      const auto ar = solve_check();
      if (!ar.isSat()) {
        res.verdict = Verdict::Undecided;
        res.detail += ar.isUnsat() ? "; active assumption set is CONTRADICTORY (every comparison holds vacuously)"
                                   : "; active assumption consistency check undecided" + cvc5_undecided_detail(ar, opts.work_budget);
        return res;
      }
    }
    // LHD_LEC_PHASE_LOG=1: report which compare point survives, one query each. The
    // composed period has no cone pass behind it, so without this a SAT verdict
    // names nothing.
    if (livehd::debug::env<"LHD_LEC_PHASE_LOG">() != nullptr) {
      for (const auto& [lbl, d] : pdiffs) {
        solver.push();
        solver.assertFormula(d);
        const auto one = solve_check();
        std::fprintf(stderr, "[LEC_PHASE] %-52s %s\n", lbl.c_str(), one.isUnsat() ? "equal" : (one.isSat() ? "DIFF" : "undecided"));
        solver.pop();
      }
    }
    solver.assertFormula(pbad);
    const auto pr = solve_check();
    if (pr.isUnsat()) {
      res.verdict = Verdict::Proven;
      if (phase_dead_state_only) {
        res.detail += "; one-sided internal state is unobservable from every common obligation";
      }
      gate_packed_scalar_step();
      return res;
    }
    // SAT here is NOT a disproof: the assumed-equal current state may be
    // unreachable. BMC-from-reset owns refutations.
    res.verdict = Verdict::Undecided;
    res.detail += pr.isSat() ? "; inductive step SAT (not a disproof: the assumed state may be unreachable, so the inductive "
                               "engine cannot check this functionality; bmc from reset can)"
                             : "; solver undecided" + cvc5_undecided_detail(pr, opts.work_budget);
    return res;
  }

  Encoder enc(tm);
  enc.set_undef_const_free(impl_x_free);
  enc.set_encode_deadline(query_deadline);
  enc.set_sub_lib(sub_lib);
  enc.set_name_alias(&name_alias);
  enc.set_collapse_defs(collapse_ptr);
  enc.set_ignore_memory(&opts.ignore_memory);
  enc.set_unobserved_outputs(&opts.unobserved_outputs);
  enc.set_release_unknown(opts.release_unknown);
  enc.set_valid_outputs(&opts.valid_outputs);
  enc.set_state_boxes(state_boxes_ptr);
  enc.set_comb_boxes(comb_boxes_ptr);
  enc.set_force_multi_clock(force_multi_clock);
  enc.set_shared_bbox(&shared_bbox);
  enc.set_box_dead_inputs(&box_dead_inputs);
  enc.set_emit_props(opts.design_assumes);
  enc.set_x_dontcare(opts.gold_x != "zero");  // ref X = don't-care (formal.lec.gold_x)
  enc.set_box_keys(&ref_box_keys);            // per-design box correspondence
  enc.set_mem_keys(&ref_mem_cut_keys);
  enc.set_phase_plan(ind_ref_plan.needs_plan() ? &ind_ref_plan : nullptr, -1);
  // State windows (see State_window): the shared current state of a windowed
  // key is the WIDE value, and the narrow side is seeded from its window, so
  // the hypothesis is exactly `narrow == wide[window]` (the next-state compare
  // below checks the same window). Only this single-step arm; the
  // phase-composed step above keeps the bit-0 alignment.
  Io_name_map<Val> window_side_shared[2];
  const Io_name_map<Val>* ind_shared[2] = {&shared, &shared};
  if (!state_windows.empty()) {
    for (const auto& [key, swin] : state_windows) {
      auto sit = shared.find(key);
      if (sit == shared.end() || ind_bitblast.contains(key)) {
        continue;
      }
      sit->second = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(swin.w_wide)), key), swin.w_wide, sit->second.is_signed};
    }
    window_side_shared[0] = shared;
    window_side_shared[1] = shared;
    for (const auto& [key, swin] : state_windows) {
      auto sit = shared.find(key);
      if (sit == shared.end() || sit->second.width != swin.w_wide) {
        continue;
      }
      window_side_shared[1 - swin.wide_side][key] = window_seed(sit->second, swin);
    }
    ind_shared[0] = &window_side_shared[0];
    ind_shared[1] = &window_side_shared[1];
    res.detail += window_note();
  }
  // ── Valid-qualified fluid-flop payloads (formal.lec.valid_qualified) ─────
  // A fluid flop (graph/fflop.hpp, expanded to fflop.v's four flops) holds a
  // payload that is don't-care while its valid is clear, and two correct
  // implementations legitimately load different garbage there. Full equality
  // of such a payload cut is then not inductive. Relate it only under its
  // (exactly paired, 1-bit) valid cut instead: the implementation's current
  // payload is seeded `v ? s : fresh` over the shared symbols, so the
  // hypothesis is `v -> q_ref == q_impl`, and the step compares the payload's
  // next state only where the reference's next valid is set (the valid's own
  // next state is compared exactly). Soundness does not depend on the guess:
  // the relation is weaker than full equality (initially true whenever full
  // equality is), it is re-proven every step, and every output obligation is
  // unchanged, so a payload an output reads while invalid still refutes the
  // step. Only this single-step arm qualifies; the phase-composed step above
  // keeps full cuts.
  absl::flat_hash_map<std::string, std::string> vq_valid_of;  // payload cut key -> its valid cut key
  absl::flat_hash_set<std::string> vq_guards;                 // the valid cut keys used as guards
  std::vector<cvc5::Term> vq_guard_terms;                     // their shared current-state symbols (case-split below)
  Io_name_map<Val> vq_side_shared;
  if ((opts.valid_qualified || !opts.state_guards.empty()) && opts.assumptions == nullptr) {
    // The driver may propose the same relation for ordinary registers.
    // Resolve hints with the same canonicalization as the encoder. Only
    // use a guard shared by both sides, and never qualify a guard itself.
    absl::flat_hash_map<std::string, std::string> hints;
    absl::flat_hash_set<std::string> exact;
    for (const auto& [payload, guard] : opts.state_guards) {
      const auto g = eff(guard);
      exact.insert(g);
      hints.try_emplace(eff(payload), g);
    }
    // (payload suffix, valid suffix) in the canonical ('.' -> '_') key: fflop.v
    // names (the Fflop expansion) and the Pyrope ___fflop_* mod's main entry.
    static constexpr std::pair<std::string_view, std::string_view> kRoles[] = {
        {      "_q", "_priv_qValidla2"},
        {"_shadowq",    "_shadowValid"},
        {     "_qr",         "_qValid"}
    };
    for (const auto& [key, w] : ind_side[0]) {
      // A windowed key qualifies too: the guard wraps whichever seed the
      // implementation gets (the wide symbol or its window).
      if (!ind_side[1].contains(key) || ind_bitblast.contains(key)) {
        continue;
      }
      if (exact.contains(key)) {
        continue;
      }
      std::string vkey;
      if (auto hint = hints.find(key); hint != hints.end()) {
        vkey = hint->second;
        if (!ind_side[0].contains(vkey) || !ind_side[1].contains(vkey) || ind_side[1].at(key) != w || state_windows.contains(key)) {
          continue;
        }
        const auto ref_guard = ind_shared[0]->find(vkey);
        const auto impl_guard = ind_shared[1]->find(vkey);
        if (ref_guard == ind_shared[0]->end() || impl_guard == ind_shared[1]->end() || ref_guard->second.term != impl_guard->second.term
            || !ref_guard->second.x_mask.isNull() || !impl_guard->second.x_mask.isNull()) {
          continue;
        }
      } else if (opts.valid_qualified) {
        for (const auto& [ps, vs] : kRoles) {
          if (key.size() > ps.size() && std::string_view(key).ends_with(ps)) {
            std::string cand = key.substr(0, key.size() - ps.size()) + std::string(vs);
            if (ind_side[0].contains(cand) && ind_side[1].contains(cand) && !hints.contains(cand)) {
              vkey = std::move(cand);
              break;
            }
          }
        }
      }
      if (vkey.empty() || ind_side[0].at(vkey) != 1 || ind_side[1].at(vkey) != 1 || ind_bitblast.contains(vkey)) {
        continue;
      }
      const auto sit = ind_shared[1]->find(key);
      const auto vit = ind_shared[1]->find(vkey);
      if (sit == ind_shared[1]->end() || vit == ind_shared[1]->end() || sit->second.term.isNull() || vit->second.term.isNull() || vit->second.width != 1
          || !sit->second.x_mask.isNull()) {
        continue;
      }
      vq_valid_of.emplace(key, vkey);
    }
    if (!vq_valid_of.empty()) {
      vq_side_shared = *ind_shared[1];
      std::vector<std::string> names;
      for (const auto& [key, vkey] : vq_valid_of) {
        const Val& s = ind_shared[1]->at(key);
        const Val& v = ind_shared[1]->at(vkey);
        cvc5::Term on = tm.mkTerm(cvc5::Kind::EQUAL, {v.term, tm.mkBitVector(1, 1)});
        cvc5::Term fr = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(s.width)), std::string("\x01vq:") + key + ":i");
        vq_side_shared[key] = Val{tm.mkTerm(cvc5::Kind::ITE, {on, s.term, fr}), s.width, s.is_signed};
        if (vq_guards.insert(vkey).second && v.term.getKind() == cvc5::Kind::CONSTANT) {
          vq_guard_terms.push_back(v.term);
        }
        names.push_back(display_name(key));
      }
      ind_shared[1] = &vq_side_shared;
      std::sort(names.begin(), names.end());
      res.detail += "; valid-qualified state: " + std::to_string(vq_valid_of.size()) + (hints.empty() ? " fluid-flop" : "")
                    + " payload cut(s) related only where their valid is set {" + join_capped(names) + "}";
    }
  }
  Encoded re = enc.encode(ref, ind_shared[0], "", &shared_mems);
  enc.set_x_dontcare(false);
  if (!re.ok) {
    res.verdict = Verdict::Undecided;
    res.unsupported = re.unsupported;
    res.budget_killed = re.budget_exhausted;
    res.detail += re.budget_exhausted ? "; " + re.error : "; ref encode failed: " + re.error;
    return res;
  }
  enc.set_box_keys(&impl_box_keys);
  enc.set_mem_keys(&impl_mem_cut_keys);
  enc.set_phase_plan(ind_impl_plan.needs_plan() ? &ind_impl_plan : nullptr, -1);
  enc.set_undef_read_free(true);
  Encoded ie = enc.encode(impl, ind_shared[1], "", &shared_mems);
  enc.set_undef_read_free(false);
  if (!ie.ok) {
    res.verdict = Verdict::Undecided;
    res.unsupported = ie.unsupported;
    res.budget_killed = ie.budget_exhausted;
    res.detail += ie.budget_exhausted ? "; " + ie.error : "; impl encode failed: " + ie.error;
    return res;
  }
  res.detail += free_undef_note(ie.free_undef.size());

  // `if (rst) m <= '0` loads the array: with the resets asserted the next contents do not depend on the state. The step proves
  // the registers equal to them from every state, so those are loaded too.
  if (!ind_unshared_mems.empty()) {
    std::vector<cvc5::Term> resets, asserted;
    for (const auto& [name, low] : detect_resets(opts, top_ins, {ref, impl})) {
      if (const auto it = shared.find(name); it != shared.end() && it->second.term.getKind() == cvc5::Kind::CONSTANT) {
        const auto zero = tm.mkBitVector(static_cast<uint32_t>(it->second.width), 0);
        resets.push_back(it->second.term);
        asserted.push_back(low ? zero : tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {zero}));
      }
    }
    std::erase_if(ind_unshared_mems, [&](const auto& mem) {
      const auto& [key, size] = mem;
      const auto& next = re.next_mem.contains(key) ? re.next_mem : ie.next_mem;
      const auto it = next.find(key);
      if (resets.empty() || it == next.end() || it->second.isNull()) {
        return false;
      }
      const auto contents = it->second.substitute(resets, asserted);
      const auto index = it->second.getSort().getArrayIndexSort().getBitVectorSize();
      for (int i = 0; i < size; ++i) {
        if (!solver.simplify(tm.mkTerm(cvc5::Kind::SELECT, {contents, tm.mkBitVector(index, static_cast<uint64_t>(i))})).isBitVectorValue()) {
          return false;
        }
      }
      return true;
    });
    for (const auto& [key, size] : ind_unshared_mems) {
      (void)size;
      res.detail += "; power-on contents differ (or only the reference has any) between memory " + key + " and its registers (BMC decides)";
    }
  }

  // ── Narrowed state: removed bits the reference still reads ───────────────
  // A sparse bit-blast group leaves the reference bits the implementation has
  // no cell for arbitrary: right for a bit nothing reads (the state sweep
  // dropped it as unobserved), wrong for a bit the reference DOES read but the
  // implementation dropped because it only ever holds one value (the sweep
  // narrows a register whose D has constant bits, and the readers then see the
  // constant there). Left arbitrary, the reference reads a value the
  // implementation can never produce and the step fails from an unreachable
  // state (minimax: `aluA_imm[31:10]` -> a spurious `nxt:addr`). So hold every
  // removed bit the reference's own obligations demand at the constant found
  // below (constant state): the hypothesis becomes `ref[kept] == impl bits &&
  // ref[held] == constant`, and the step compares the reference's next state of
  // each held bit against that constant, so a removed bit that is not constant
  // (a real narrowing bug) refutes the step instead of being assumed.
  absl::flat_hash_map<std::string, std::vector<int>> ind_open_holes;  // ref key -> removed bits the reference reads
  if (!ind_sparse_bits.empty()) {
    std::vector<std::string> keys(ind_sparse_bits.begin(), ind_sparse_bits.end());
    std::sort(keys.begin(), keys.end());
    const auto demand = state_bit_demand(re, keys);
    for (const auto& key : keys) {
      auto dit = demand.find(key);
      auto sit = shared.find(key);
      if (dit == demand.end() || sit == shared.end()) {
        continue;
      }
      const auto& bits = ind_bitblast.at(key);
      std::vector<int> holes;
      for (int i = 0; i < std::min(static_cast<int>(bits.size()), sit->second.width); ++i) {
        if (bits[static_cast<size_t>(i)].empty() && dit->second.test(i)) {
          holes.push_back(i);
        }
      }
      if (!holes.empty()) {
        ind_open_holes.emplace(key, std::move(holes));
      }
    }
  }

  // ── Merged state: a reference register the implementation folded away ────
  // synth.merge_registers deletes a register that is the same machine as
  // another (same clock, enables, reset, initial value and D) and moves its
  // readers to the survivor, so the reference keeps a register with no
  // counterpart whose current state the outputs DO read. Left as a free
  // symbol, every cone reading it diverges and the induction cannot close.
  // Find, in the reference, which one-sided registers are the same machine as
  // a paired register: a partition refinement (van Eijk's signal
  // correspondence, structural) over the next-state terms, where every member
  // register's current state is replaced by its class's representative, split
  // until each class's members compute the same next-state term. A one-sided
  // register whose class holds a paired register then shares that register's
  // current state (the hypothesis `R == P`), and the step compares R's next
  // state with P's, so a guess that is not inductive costs only the proof.
  // Initial values must agree (no inductive base otherwise).
  absl::flat_hash_map<std::string, std::string> ind_merged;  // one-sided ref key -> paired ref key holding the same value
  std::vector<std::string> ind_lonely;                       // one-sided ref registers some obligation reads, sorted
  if (opts.assumptions == nullptr) {
    const std::string nxt_pfx("\x01nxt:");
    std::vector<std::string> lonely;
    for (const auto& [key, w] : ind_side[0]) {
      if (ind_side[1].contains(key) || ind_bitblast.contains(key) || ind_tied_state.contains("nxt:" + display_name(key)) || re.inputs.contains(key + "\x02p0")
          || !re.outputs.contains(nxt_pfx + key)) {
        continue;
      }
      auto sit = shared.find(key);
      if (sit != shared.end() && !sit->second.term.isNull() && sit->second.term.getKind() == cvc5::Kind::CONSTANT) {
        lonely.push_back(key);
      }
    }
    std::sort(lonely.begin(), lonely.end());
    if (!lonely.empty()) {
      // Only state some obligation reads needs a partner; the rest is excused
      // as unobservable one-sided state.
      const auto demand = state_bit_demand(re, lonely);
      std::erase_if(lonely, [&](const std::string& k) {
        auto it = demand.find(k);
        return it == demand.end() || !it->second.any();
      });
    }
    if (!lonely.empty()) {
      auto init_text = [&](const std::string& key) {
        auto it = ind_ref_init_text.find(key);
        return it == ind_ref_init_text.end() ? std::string("-") : it->second;
      };
      auto shape = [&](const std::string& key) {
        const auto& v = shared.at(key);
        return std::to_string(v.width) + (v.is_signed ? "s" : "u") + "/" + init_text(key);
      };
      absl::flat_hash_set<std::string> lonely_shapes;
      for (const auto& k : lonely) {
        lonely_shapes.insert(shape(k));
      }
      // Members: the one-sided registers plus every paired register of a shape
      // one of them has. A paired register qualifies when its reference
      // current state IS its shared symbol (no window, bridge or hole mask).
      std::vector<State_member> members;
      absl::flat_hash_map<std::string, size_t> cls_of_shape;
      auto add_member = [&](const std::string& key, bool paired) {
        const auto& sv = shared.at(key);
        auto cur = re.inputs.find(key);
        auto nxt = re.outputs.find(nxt_pfx + key);
        if (cur == re.inputs.end() || nxt == re.outputs.end() || cur->second.term != sv.term || nxt->second.width != sv.width || !cur->second.x_mask.isNull()) {
          return;
        }
        const auto [it, added] = cls_of_shape.try_emplace(shape(key), cls_of_shape.size());
        members.push_back(State_member{key, sv.term, nxt->second.term, paired, it->second});
      };
      for (const auto& k : lonely) {
        add_member(k, false);
      }
      std::vector<std::string> partners;
      for (const auto& [key, w] : ind_side[0]) {
        if (!ind_side[1].contains(key) && !ind_bitblast.contains(key)) {
          continue;
        }
        auto sit = shared.find(key);
        if (sit == shared.end() || sit->second.term.isNull() || sit->second.term.getKind() != cvc5::Kind::CONSTANT || ind_open_holes.contains(key)
            || !lonely_shapes.contains(shape(key))) {
          continue;
        }
        partners.push_back(key);
      }
      std::sort(partners.begin(), partners.end());
      for (const auto& k : partners) {
        add_member(k, true);
      }
      ind_merged = state_partners(std::move(members));
    }
    ind_lonely = std::move(lonely);
  }

  // ── Constant state: reference state the implementation reads as a constant ─
  // The state sweep (and a mapper folding a storage whose every write stores
  // the same word) removes state that only ever holds one value: a one-sided
  // register, a removed bit of a narrowed one, or a whole one-sided memory (a
  // FIFO of a field tied off upstream). They feed each other -- the memory's
  // word goes to an output register's bit -- so one dataflow over all of them
  // proposes the constants (constant_state_bits). Each is held in the
  // hypothesis and its next state is compared with the constant every step. A
  // value with no power-on state of its own is a reference X, chosen to be it.
  absl::flat_hash_map<std::string, Val> ind_constant;             // one-sided ref register -> the constant it always holds
  absl::flat_hash_map<std::string, std::string> ind_held_bits;    // narrowed ref register -> '0'/'1' per held bit, '-' elsewhere
  std::vector<std::pair<std::string, cvc5::Term>> ind_const_mem;  // one-sided ref memory -> the word every entry always holds
  Io_name_map<Val> ref_fix_shared;                                // the reference's seeds with these relations
  Io_name_map<cvc5::Term> ref_fix_mems;
  const Io_name_map<cvc5::Term>* ind_ref_mems = &shared_mems;
  {
    const std::string nxt_pfx("\x01nxt:");
    const char free_start = opts.gold_x == "zero" ? 'x' : '-';
    std::vector<State_word> words;
    std::vector<std::string> regs;  // of words[0..]: the narrowed registers, then the one-sided ones
    auto add_reg = [&](const std::string& key, bool one_sided) {
      const auto& sv = shared.at(key);
      auto cur = re.inputs.find(key);
      auto nxt = re.outputs.find(nxt_pfx + key);
      if (sv.term.getKind() != cvc5::Kind::CONSTANT || cur == re.inputs.end() || nxt == re.outputs.end() || cur->second.term != sv.term
          || nxt->second.width != sv.width || !cur->second.x_mask.isNull()) {
        return;
      }
      auto it = ind_ref_start.find(key);
      auto start = it == ind_ref_start.end() ? std::string(static_cast<size_t>(sv.width), free_start) : it->second;
      if (static_cast<int>(start.size()) != sv.width) {
        return;
      }
      if (!one_sided) {
        std::string only(start.size(), 'x');  // the bits the implementation keeps are the pair's, not free
        for (const int i : ind_open_holes.at(key)) {
          only[static_cast<size_t>(i)] = start[static_cast<size_t>(i)];
        }
        start = std::move(only);
      }
      // An X the reference loads may take any value, so it changes nothing.
      auto unknown = fit_x_mask_to(tm, nxt->second, sv.width);
      regs.push_back(key);
      auto& w = words.emplace_back();
      w.start = std::move(start);
      w.reads.push_back(sv.term);
      w.loads.push_back({.value = nxt->second.term, .mask = unknown.isNull() ? unknown : tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {unknown})});
    };
    std::vector<std::string> narrowed;
    for (const auto& [key, holes] : ind_open_holes) {
      narrowed.push_back(key);
    }
    std::sort(narrowed.begin(), narrowed.end());
    for (const auto& key : narrowed) {
      add_reg(key, false);
    }
    const size_t n_narrowed = regs.size();
    for (const auto& key : ind_lonely) {
      if (!ind_merged.contains(key)) {
        add_reg(key, true);
      }
    }
    std::vector<std::string> mems;  // of words[regs.size()..]: the one-sided memories, then the combinational ones
    size_t n_held_mems = 0;
    if (opts.gold_x != "zero" && opts.assumptions == nullptr) {
      const auto inits = collect_memory_inits(ref);
      auto skip = collect_memory_images(ref);
      for (const auto& br : bridges) {
        skip.insert(br.mem_key);
      }
      for (const auto& [key, ports] : re.mem_wr) {
        auto arr = shared_mems.find(key);
        if (!skip.contains(key) && !re.mem_whole.contains(key) && re.next_mem.contains(key) && !ie.next_mem.contains(key) && arr != shared_mems.end()
            && arr->second.getKind() == cvc5::Kind::CONSTANT) {
          mems.push_back(key);
        }
      }
      n_held_mems = mems.size();
      for (const auto& [key, ports] : re.mem_rd) {
        // No state: it only carries what this step stores to its readers.
        if (!re.next_mem.contains(key) && !skip.contains(key) && (re.mem_wr.contains(key) || re.mem_whole.contains(key))) {
          mems.push_back(key);
        }
      }
      std::sort(mems.begin(), mems.begin() + static_cast<std::ptrdiff_t>(n_held_mems));
      std::sort(mems.begin() + static_cast<std::ptrdiff_t>(n_held_mems), mems.end());
      for (const auto& key : mems) {
        auto& w = words.emplace_back();
        auto rd = re.mem_rd.find(key);
        auto wr = re.mem_wr.find(key);
        const auto bits = rd != re.mem_rd.end() && !rd->second.empty() ? rd->second.front().dout.getSort().getBitVectorSize()
                                                                       : wr->second.front().din.getSort().getBitVectorSize();
        w.start.assign(bits, '-');
        if (auto init = inits.find(key); init != inits.end()) {  // MSB first, entry 0 lowest: the value all entries share
          for (size_t i = 0; i < init->second.size(); ++i) {
            const char c = init->second[init->second.size() - 1 - i];
            char& b = w.start[i % w.start.size()];
            b = c == '?' || c == b ? b : b == '-' ? c : 'x';
          }
        }
        if (wr != re.mem_wr.end()) {
          for (const auto& p : wr->second) {
            w.loads.push_back({.value = p.din, .mask = p.wmask});
          }
        }
        if (auto whole = re.mem_whole.find(key); whole != re.mem_whole.end() && !whole->second.bus.isNull()) {
          for (uint32_t lo = 0; lo + bits <= whole->second.bus.getSort().getBitVectorSize(); lo += bits) {
            w.loads.push_back({.value = tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {lo + bits - 1, lo}), {whole->second.bus}), .mask = {}});
          }
        }
        if (rd != re.mem_rd.end()) {
          for (const auto& p : rd->second) {
            if (!p.value.isNull()) {
              w.reads.push_back(p.dout);
            }
          }
        }
      }
    }
    std::vector<std::string> held;
    if (!words.empty()) {
      // Only whole one-sided registers and memories are held below, so one with
      // some constant bits must not support another's constant.
      for (bool settled = false; !settled;) {
        held = constant_state_bits(words);
        settled = true;
        for (size_t i = n_narrowed; i < regs.size() + n_held_mems; ++i) {
          if (held[i].contains('x') && held[i].find_first_not_of('x') != std::string::npos) {
            words[i].start.assign(words[i].start.size(), 'x');
            settled = false;
          }
        }
      }
    }
    const auto word_value = [&](const std::string& lsb_first) {
      return tm.mkBitVector(static_cast<uint32_t>(lsb_first.size()), std::string(lsb_first.rbegin(), lsb_first.rend()), 2);
    };
    for (size_t i = n_narrowed; i < regs.size(); ++i) {
      if (!held[i].contains('x')) {
        const auto& sv = shared.at(regs[i]);
        ind_constant.emplace(regs[i], Val{word_value(held[i]), sv.width, sv.is_signed});
      }
    }
    for (size_t i = 0; i < n_held_mems; ++i) {
      if (const auto& word = held[regs.size() + i]; !word.contains('x')) {
        ind_const_mem.emplace_back(mems[i], word_value(word));
      }
    }
    // A demanded bit the dataflow did not settle is still tried at zero (the
    // sweep's other narrowings, e.g. an arithmetic result that stays small).
    for (const auto& key : narrowed) {
      const auto it = std::find(regs.begin(), regs.begin() + static_cast<std::ptrdiff_t>(n_narrowed), key);
      const auto* found = it == regs.begin() + static_cast<std::ptrdiff_t>(n_narrowed) ? nullptr : &held[static_cast<size_t>(it - regs.begin())];
      const auto st = ind_ref_start.find(key);
      std::string bits(static_cast<size_t>(shared.at(key).width), '-');
      for (const int i : ind_open_holes.at(key)) {
        const auto b = static_cast<size_t>(i);
        if (found != nullptr && (*found)[b] != 'x') {
          bits[b] = (*found)[b];
        } else if (st == ind_ref_start.end() || (b < st->second.size() && st->second[b] != '1' && st->second[b] != 'x')) {
          bits[b] = '0';
        }
      }
      if (bits.find_first_not_of('-') != std::string::npos) {
        ind_held_bits.emplace(key, std::move(bits));
      }
    }
    if (livehd::debug::env<"LHD_LEC_DUMP_OBS">() != nullptr) {
      for (const auto& k : ind_lonely) {
        auto it = ind_merged.find(k);
        std::fprintf(stderr, "[LEC_MERGE] %s -> %s\n", k.c_str(),
                     ind_constant.contains(k) ? "constant"
                     : it == ind_merged.end() ? "(no twin among the paired registers)"
                                              : it->second.c_str());
      }
      for (size_t i = regs.size(); i < words.size(); ++i) {
        std::fprintf(stderr, "[LEC_MERGE] mem:%s -> %s\n", mems[i - regs.size()].c_str(), std::string(held[i].rbegin(), held[i].rend()).c_str());
      }
    }
  }

  if (!ind_held_bits.empty() || !ind_merged.empty() || !ind_constant.empty() || !ind_const_mem.empty()) {
    ref_fix_shared = *ind_shared[0];
    int held_bits = 0;
    bool held_ones = false;
    for (const auto& [key, held] : ind_held_bits) {
      auto& v = ref_fix_shared.at(key);
      const auto w = static_cast<uint32_t>(v.width);
      std::string mask(held.rbegin(), held.rend());  // MSB first: 1 = the bit stays the shared symbol's
      std::string ones = mask;
      held_bits += static_cast<int>(std::ranges::count_if(held, [](char c) { return c != '-'; }));
      held_ones = held_ones || held.contains('1');
      std::ranges::replace_if(mask, [](char c) { return c == '1'; }, '0');
      std::ranges::replace(mask, '-', '1');
      std::ranges::replace(ones, '-', '0');
      v.term = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {v.term, tm.mkBitVector(w, mask, 2)});
      if (held.contains('1')) {
        v.term = tm.mkTerm(cvc5::Kind::BITVECTOR_OR, {v.term, tm.mkBitVector(w, ones, 2)});
      }
    }
    if (!ind_const_mem.empty()) {
      ref_fix_mems = shared_mems;
      for (const auto& [key, word] : ind_const_mem) {
        auto& arr = ref_fix_mems.at(key);
        arr = tm.mkConstArray(arr.getSort(), word);
      }
      ind_ref_mems = &ref_fix_mems;
    }
    for (const auto& [key, partner] : ind_merged) {
      ref_fix_shared[key] = shared.at(partner);
    }
    for (const auto& [key, value] : ind_constant) {
      ref_fix_shared[key] = value;
    }
    enc.set_x_dontcare(opts.gold_x != "zero");
    enc.set_box_keys(&ref_box_keys);
    enc.set_mem_keys(&ref_mem_cut_keys);
    enc.set_phase_plan(ind_ref_plan.needs_plan() ? &ind_ref_plan : nullptr, -1);
    Encoded re2 = enc.encode(ref, &ref_fix_shared, "", ind_ref_mems);
    enc.set_x_dontcare(false);
    if (re2.ok) {
      re = std::move(re2);
      ind_shared[0] = &ref_fix_shared;
      if (!ind_held_bits.empty()) {
        res.detail += "; narrowed state: " + std::to_string(held_bits) + " removed bit(s) of " + std::to_string(ind_held_bits.size())
                      + " register(s) the reference reads held at " + (held_ones ? "the constant they always hold" : "zero") + " (rechecked each step)";
      }
      if (!ind_merged.empty()) {
        std::vector<std::string> names;
        for (const auto& [key, partner] : ind_merged) {
          names.push_back(display_name(key) + "=" + display_name(partner));
          ind_tied_state.insert("nxt:" + display_name(key));
        }
        std::sort(names.begin(), names.end());
        res.detail += "; merged state: " + std::to_string(ind_merged.size())
                      + " one-sided reference register(s) share a paired register's state (rechecked each step) {" + join_capped(names) + "}";
      }
      if (!ind_constant.empty()) {
        std::vector<std::string> names;
        for (const auto& [key, value] : ind_constant) {
          names.push_back(display_name(key));
          ind_tied_state.insert("nxt:" + display_name(key));
        }
        std::sort(names.begin(), names.end());
        res.detail += "; constant state: " + std::to_string(ind_constant.size())
                      + " one-sided reference register(s) held at the constant they always hold (rechecked each step) {" + join_capped(names) + "}";
      }
      if (!ind_const_mem.empty()) {
        std::vector<std::string> names;
        for (const auto& [key, word] : ind_const_mem) {
          names.push_back(display_name(key));
          ind_tied_state.insert("mem:" + display_name(key));
        }
        res.detail += "; constant memory: " + std::to_string(ind_const_mem.size())
                      + " one-sided reference memory(s) held at the one word every write stores (rechecked each step) {" + join_capped(names) + "}";
      }
    } else {
      ind_held_bits.clear();
      ind_merged.clear();
      ind_constant.clear();
      ind_const_mem.clear();
      ind_ref_mems = &shared_mems;
    }
  }

  // ── Replicated state: an implementation register that copies another ───
  // The mirror of the merged state above. synth.fanout.replicate (and a
  // placement's register replicas) add registers that are the same machine as
  // a paired one -- same clock, enable, reset, initial value and D -- so the
  // implementation keeps a register with no reference counterpart whose
  // current state the outputs DO read. Left free, the induction cannot close.
  // The same structural signal correspondence, on the implementation's
  // next-state terms, finds the paired register each one copies; the one-sided
  // register then shares that register's current state, and the step compares
  // its next state with the partner's, so a wrong guess costs only the proof.
  absl::flat_hash_map<std::string, std::string> ind_impl_merged;  // one-sided impl key -> paired impl key holding the same value
  Io_name_map<Val> impl_fix_shared;
  if (opts.assumptions == nullptr) {
    const std::string nxt_pfx("\x01nxt:");
    std::vector<std::string> lonely;
    for (const auto& [key, w] : ind_side[1]) {
      if (ind_side[0].contains(key) || ind_tied_state.contains("nxt:" + display_name(key)) || ie.inputs.contains(key + "\x02p0")
          || !ie.outputs.contains(nxt_pfx + key)) {
        continue;
      }
      auto sit = ind_shared[1]->find(key);
      if (sit != ind_shared[1]->end() && !sit->second.term.isNull() && sit->second.term.getKind() == cvc5::Kind::CONSTANT) {
        lonely.push_back(key);
      }
    }
    std::sort(lonely.begin(), lonely.end());
    if (!lonely.empty()) {
      const auto demand = state_bit_demand(ie, lonely);
      std::erase_if(lonely, [&](const std::string& k) {
        auto it = demand.find(k);
        return it == demand.end() || !it->second.any();
      });
    }
    if (!lonely.empty()) {
      auto shape = [&](const std::string& key) {
        const auto& v = ind_shared[1]->at(key);
        auto it = ind_impl_init_text.find(key);
        return std::to_string(v.width) + (v.is_signed ? "s" : "u") + "/" + (it == ind_impl_init_text.end() ? std::string("-") : it->second);
      };
      absl::flat_hash_set<std::string> lonely_shapes;
      for (const auto& k : lonely) {
        lonely_shapes.insert(shape(k));
      }
      std::vector<State_member> members;
      absl::flat_hash_map<std::string, size_t> cls_of_shape;
      auto add_member = [&](const std::string& key, bool paired) {
        const auto& sv = ind_shared[1]->at(key);
        auto cur = ie.inputs.find(key);
        auto nxt = ie.outputs.find(nxt_pfx + key);
        if (cur == ie.inputs.end() || nxt == ie.outputs.end() || cur->second.term != sv.term || nxt->second.width != sv.width || !cur->second.x_mask.isNull()) {
          return;
        }
        const auto [it, added] = cls_of_shape.try_emplace(shape(key), cls_of_shape.size());
        members.push_back(State_member{key, sv.term, nxt->second.term, paired, it->second});
      };
      for (const auto& k : lonely) {
        add_member(k, false);
      }
      std::vector<std::string> partners;
      for (const auto& [key, w] : ind_side[1]) {
        if (!ind_side[0].contains(key) || ind_tied_state.contains("nxt:" + display_name(key))) {
          continue;
        }
        auto sit = ind_shared[1]->find(key);
        if (sit == ind_shared[1]->end() || sit->second.term.isNull() || sit->second.term.getKind() != cvc5::Kind::CONSTANT
            || !lonely_shapes.contains(shape(key))) {
          continue;
        }
        partners.push_back(key);
      }
      std::sort(partners.begin(), partners.end());
      for (const auto& k : partners) {
        add_member(k, true);
      }
      ind_impl_merged = state_partners(std::move(members));
    }
  }
  if (!ind_impl_merged.empty()) {
    impl_fix_shared = *ind_shared[1];
    for (const auto& [key, partner] : ind_impl_merged) {
      impl_fix_shared[key] = ind_shared[1]->at(partner);
    }
    enc.set_x_dontcare(false);
    enc.set_box_keys(&impl_box_keys);
    enc.set_mem_keys(&impl_mem_cut_keys);
    enc.set_phase_plan(ind_impl_plan.needs_plan() ? &ind_impl_plan : nullptr, -1);
    enc.set_undef_read_free(true);
    Encoded ie2 = enc.encode(impl, &impl_fix_shared, "", &shared_mems);
    enc.set_undef_read_free(false);
    if (ie2.ok) {
      ie = std::move(ie2);
      ind_shared[1] = &impl_fix_shared;
      std::vector<std::string> names;
      for (const auto& [key, partner] : ind_impl_merged) {
        names.push_back(display_name(key) + "=" + display_name(partner));
        ind_tied_state.insert("nxt:" + display_name(key));
      }
      std::sort(names.begin(), names.end());
      res.detail += "; replicated state: " + std::to_string(ind_impl_merged.size())
                    + " one-sided implementation register(s) share a paired register's state (rechecked each step) {" + join_capped(names) + "}";
    } else {
      ind_impl_merged.clear();
    }
  }

  // ── Observability (bit-level cone-of-influence) of the flop cuts ─────────
  // A cut bit that reaches no compared obligation -- not a primary output, a
  // box input, a property or a memory port, directly or through other
  // observable cut bits -- cannot make the designs differ, so it need not be
  // in the induction hypothesis (the shared current state) nor in the step
  // (its next state). The canonical case is bedrock's upper-triangle state
  // matrix: the ref flop keeps the lower triangle that nothing reads, the impl
  // stores zeros there, and full-width equality is not inductive. observe.hpp
  // PROPOSES the smaller relation; it is then built for real: the side that
  // gives up bits is RE-ENCODED with a current state whose unkept bits are
  // fresh symbols, and only the kept next-state bits are compared below. Every
  // obligation is still solved, so a wrong proposal costs a proof, never
  // soundness (the relation is weaker than full equality, hence initially
  // true whenever full equality is). Only this single-step arm reduces; the
  // phase-composed step above keeps full cuts.
  absl::flat_hash_map<std::string, Obs_plan> obs_plan;
  if (opts.assumptions == nullptr && livehd::debug::env<"LHD_LEC_OBS_OFF">() == nullptr) {
    // Current-state symbols some OTHER shared entry is built from (a bit-blast
    // or packed/scalar bridge slices one): freeing their bits would split the
    // two readings of one state, so those cuts stay whole.
    absl::flat_hash_set<cvc5::Term> derived_from;
    for (const auto& [k, v] : shared) {
      if (v.term.isNull() || v.term.getKind() == cvc5::Kind::CONSTANT) {
        continue;
      }
      std::vector<cvc5::Term> st{v.term};
      while (!st.empty()) {
        auto t = st.back();
        st.pop_back();
        if (t.getKind() == cvc5::Kind::CONSTANT) {
          derived_from.insert(t);
          continue;
        }
        for (size_t i = 0; i < t.getNumChildren(); ++i) {
          st.push_back(t[i]);
        }
      }
    }
    // A merge partner's current state also seeds a one-sided register, so its
    // bits stay whole (freeing them would split the two readings).
    absl::flat_hash_set<std::string> merge_partners;
    for (const auto& [key, partner] : ind_merged) {
      merge_partners.insert(partner);
    }
    for (const auto& [key, partner] : ind_impl_merged) {
      merge_partners.insert(partner);
    }
    std::vector<Obs_candidate> cands;
    const std::string nxt_pfx("\x01nxt:");
    for (const auto& [key, w] : ind_side[0]) {
      if (!ind_side[1].contains(key) || ind_bitblast.contains(key) || ind_tied_state.contains("nxt:" + display_name(key)) || merge_partners.contains(key)
          || vq_guards.contains(key) || vq_valid_of.contains(key)) {
        continue;
      }
      const auto sit = shared.find(key);
      if (sit == shared.end() || sit->second.term.isNull() || sit->second.term.getKind() != cvc5::Kind::CONSTANT || derived_from.contains(sit->second.term)) {
        continue;
      }
      Obs_candidate c;
      c.key = key;
      bool ok = true;
      for (int s = 0; s < 2 && ok; ++s) {
        const Encoded& e = s == 0 ? re : ie;
        const auto cur = e.inputs.find(key);
        const auto nxt = e.outputs.find(nxt_pfx + key);
        // A pipelined flop's hidden stages are per-side state of their own.
        if (cur == e.inputs.end() || nxt == e.outputs.end() || e.inputs.contains(key + "\x02p0") || !cur->second.x_mask.isNull()
            || nxt->second.width != cur->second.width || cur->second.width < sit->second.width) {
          ok = false;
          break;
        }
        // The seeded state must BE the shared symbol, or its extension.
        const auto& ct = cur->second.term;
        ok = ct == sit->second.term
             || (ct.getNumChildren() == 1 && ct[0] == sit->second.term
                 && (ct.getKind() == cvc5::Kind::BITVECTOR_ZERO_EXTEND || ct.getKind() == cvc5::Kind::BITVECTOR_SIGN_EXTEND));
        c.cur[s] = cur->second;
        c.next[s] = nxt->second;
      }
      if (ok) {
        cands.push_back(std::move(c));
      }
    }
    if (!cands.empty()) {
      obs_plan = plan_observability(re, ie, cands);
    }
    if (livehd::debug::env<"LHD_LEC_DUMP_OBS">() != nullptr) {
      std::fprintf(stderr, "[LEC_OBS] %zu candidate cut(s), %zu reduced\n", cands.size(), obs_plan.size());
    }
    if (!obs_plan.empty()) {
      // The wider side (the impl on a tie) gives up its unkept bits; the other
      // keeps the shared symbol, whose unkept bits then occur on one side only.
      Io_name_map<Val> side_shared[2] = {*ind_shared[0], *ind_shared[1]};
      bool touched[2] = {false, false};
      for (const auto& [key, p] : obs_plan) {
        const int s = p.w_ref > p.w_impl ? 0 : 1;
        side_shared[s][key]
            = free_unkept_bits(tm, shared.at(key), s == 0 ? p.w_ref : p.w_impl, p.keep, std::string("\x01unobs:") + key + (s == 0 ? ":r" : ":i") + ":");
        touched[s] = true;
      }
      Encoded re2, ie2;
      bool reenc_ok = true;
      if (touched[0]) {
        enc.set_x_dontcare(opts.gold_x != "zero");
        enc.set_box_keys(&ref_box_keys);
        enc.set_mem_keys(&ref_mem_cut_keys);
        enc.set_phase_plan(ind_ref_plan.needs_plan() ? &ind_ref_plan : nullptr, -1);
        re2 = enc.encode(ref, &side_shared[0], "", ind_ref_mems);
        enc.set_x_dontcare(false);
        reenc_ok = re2.ok;
      }
      if (reenc_ok && touched[1]) {
        enc.set_box_keys(&impl_box_keys);
        enc.set_mem_keys(&impl_mem_cut_keys);
        enc.set_phase_plan(ind_impl_plan.needs_plan() ? &ind_impl_plan : nullptr, -1);
        enc.set_undef_read_free(true);
        ie2 = enc.encode(impl, &side_shared[1], "", &shared_mems);
        enc.set_undef_read_free(false);
        reenc_ok = ie2.ok;
      }
      if (!reenc_ok) {
        obs_plan.clear();  // keep the full-width cuts
      } else {
        if (touched[0]) {
          re = std::move(re2);
        }
        if (touched[1]) {
          ie = std::move(ie2);
        }
        int freed = 0;
        std::vector<std::string> keys;
        for (const auto& [key, p] : obs_plan) {
          freed += std::max(p.w_ref, p.w_impl) - static_cast<int>(p.keep.size());
          keys.push_back(display_name(key));
        }
        std::sort(keys.begin(), keys.end());
        res.detail += "; observability: " + std::to_string(freed) + " unobservable state bit(s) of " + std::to_string(obs_plan.size())
                      + " cut(s) left out of the obligation {" + join_capped(keys) + "}";
        if (livehd::debug::env<"LHD_LEC_DUMP_OBS">() != nullptr) {
          for (const auto& [key, p] : obs_plan) {
            std::string kept;
            for (size_t i = 0; i < p.keep.size(); ++i) {
              kept += (i != 0 ? "," : "") + std::to_string(p.keep[i]);
            }
            std::fprintf(stderr, "[LEC_OBS] %s w_ref=%d w_impl=%d keep={%s}\n", key.c_str(), p.w_ref, p.w_impl, kept.c_str());
          }
        }
      }
    }
  }

  // Tie deferred memory-read douts to their select(array, addr) values.
  for (const auto& [l, r] : re.equalities) {
    solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
  }
  for (const auto& [l, r] : ie.equalities) {
    solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
  }
  if (opts.design_assumes) {
    assert_design_assumptions(tm, solver, re);
    assert_design_assumptions(tm, solver, ie);
  }
  if (opts.assumptions != nullptr) {
    std::string helper_error;
    if (!assert_monitor_assumptions(tm, solver, enc, opts.assumptions, shared, shared, ie, "ind_", helper_error)) {
      res.verdict = Verdict::Undecided;
      res.detail += "; " + helper_error;
      return res;
    }
  }

  // ── Bridge miter: bank-flop next state vs select(memory_next, i) ──────────
  // Consume the memory<->flop-bank bridges resolved above. The bank-flop next
  // states and the paired memory's next array are pulled from whichever design
  // owns each, and these keys are recorded so the generic miter below does NOT
  // re-report them as unmatched cut points.
  absl::flat_hash_set<std::string> bridged_ref_out, bridged_impl_out, bridged_ref_mem, bridged_impl_mem;
  std::vector<cvc5::Term> bridge_diffs;
  for (const auto& br : bridges) {
    const Encoded& bank_enc = br.mem_in_impl ? re : ie;  // design holding the flop bank
    const Encoded& mem_enc = br.mem_in_impl ? ie : re;   // design holding the Memory
    auto& bank_out_set = br.mem_in_impl ? bridged_ref_out : bridged_impl_out;
    auto& mem_set = br.mem_in_impl ? bridged_impl_mem : bridged_ref_mem;
    auto mem_it = mem_enc.next_mem.find(br.mem_key);
    if (mem_it == mem_enc.next_mem.end()) {
      continue;  // memory had no next-state (shouldn't happen) -> leave unmatched
    }
    mem_set.insert(br.mem_key);
    if (!br.wide_flop_key.empty()) {
      std::string nxt_key = std::string("\x01nxt:") + br.wide_flop_key;
      bank_out_set.insert(nxt_key);
      auto fit_it = bank_enc.outputs.find(nxt_key);
      if (fit_it == bank_enc.outputs.end()) {
        continue;
      }
      std::vector<cvc5::Term> entries;
      entries.reserve(static_cast<size_t>(br.size));
      for (int i = br.size - 1; i >= 0; --i) {
        entries.push_back(tm.mkTerm(cvc5::Kind::SELECT, {mem_it->second, tm.mkBitVector(static_cast<uint32_t>(br.addr_w), static_cast<uint64_t>(i))}));
      }
      if (entries.empty()) {
        continue;
      }
      cvc5::Term bus = entries.front();
      for (size_t i = 1; i < entries.size(); ++i) {
        bus = tm.mkTerm(cvc5::Kind::BITVECTOR_CONCAT, {bus, entries[i]});
      }
      const int w = br.size * br.bits;
      bridge_diffs.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, fit_it->second, w), fit_to(tm, Val{bus, w, false}, w)}));
      continue;
    }
    for (size_t i = 0; i < br.flop_keys.size(); ++i) {
      cvc5::Term sel = select_const_index(tm, mem_it->second, tm.mkBitVector(static_cast<uint32_t>(br.addr_w), static_cast<uint64_t>(i)));
      if (i < br.bit_keys.size() && !br.bit_keys[i].empty()) {
        // bit-blasted entry: cell b's next state vs bit b of the entry's next value
        for (size_t b = 0; b < br.bit_keys[i].size(); ++b) {
          std::string bkey = std::string("\x01nxt:") + br.bit_keys[i][b];
          bank_out_set.insert(bkey);
          auto bit_it = bank_enc.outputs.find(bkey);
          if (bit_it == bank_enc.outputs.end()) {
            continue;
          }
          auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(b), static_cast<uint32_t>(b)});
          cvc5::Term mbit = tm.mkTerm(op, {sel});
          bridge_diffs.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, bit_it->second, 1), mbit}));
        }
        continue;
      }
      std::string nxt_key = std::string("\x01nxt:") + br.flop_keys[i];
      bank_out_set.insert(nxt_key);
      auto fit_it = bank_enc.outputs.find(nxt_key);
      if (fit_it == bank_enc.outputs.end()) {
        continue;
      }
      int w = std::max(br.flop_w[i], br.bits);
      cvc5::Term bnk = fit_to(tm, fit_it->second, w);
      cvc5::Term mem = fit_to(tm, Val{sel, br.bits, false}, w);
      bridge_diffs.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {bnk, mem}));
    }
  }

  // ── Structural correspondence + miter over the COMMON outputs ─────────────
  // Rather than bail on the FIRST unmatched cut point (which made `lhd lec`
  // un-iterable when two designs don't yet expose the same state set), collect
  // ALL unmatched outputs / memories on each side and STILL miter the ones that
  // DO correspond. A non-empty unmatched set blocks a definitive Proven (the
  // correspondence is incomplete), but the matched-portion result + per-output
  // divergences are exactly the signal needed to drive the design — and the LEC's
  // own cut-correspondence — toward agreement.
  cvc5::Term bad;
  std::vector<std::pair<std::string, cvc5::Term>> ind_diffs;  // per-cut diffs for decomposed proof
  absl::flat_hash_map<size_t, std::string> mem_key_of;        // ind_diffs index -> raw memory cut key
  // Memory keys whose two next-state terms are the SAME term, so no cut was
  // built at all. They are proven equal by construction and seed `mem_proven`.
  absl::flat_hash_set<std::string> mem_equal_terms;
  for (const auto& t : bridge_diffs) {  // bank<->memory next-state equalities
    bad = bad.isNull() ? t : tm.mkTerm(cvc5::Kind::OR, {bad, t});
    ind_diffs.push_back({"bridge", t});
  }
  // A one-sided memory held at one word keeps it iff every write stores that
  // word in the bits it writes (the chain starts from the held contents).
  // Without the memory's write records there is nothing to recheck: it stays an
  // unmatched cut.
  for (const auto& [key, word] : ind_const_mem) {
    auto wit = re.mem_wr.find(key);
    if (wit == re.mem_wr.end()) {
      continue;
    }
    bridged_ref_mem.insert(key);
    for (const auto& p : wit->second) {
      auto other = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {p.wmask, tm.mkTerm(cvc5::Kind::BITVECTOR_XOR, {p.din, word})});
      auto t = tm.mkTerm(cvc5::Kind::DISTINCT, {other, tm.mkBitVector(word.getSort().getBitVectorSize(), 0)});
      bad = bad.isNull() ? t : tm.mkTerm(cvc5::Kind::OR, {bad, t});
      ind_diffs.push_back({"held:" + display_name(key), t});
    }
  }
  // A merged one-sided register's next state is compared with its partner's,
  // a constant one's with its constant.
  for (const auto& [key, partner] : ind_merged) {
    auto pit = re.outputs.find(std::string("\x01nxt:") + partner);
    if (pit != re.outputs.end() && !ie.outputs.contains(std::string("\x01nxt:") + key)) {
      ie.outputs[std::string("\x01nxt:") + key] = pit->second;
    }
  }
  for (const auto& [key, value] : ind_constant) {
    ie.outputs.try_emplace(std::string("\x01nxt:") + key, value);
  }
  // A replicated one-sided implementation register's next state is compared with its partner's.
  for (const auto& [key, partner] : ind_impl_merged) {
    auto pit = ie.outputs.find(std::string("\x01nxt:") + partner);
    if (pit != ie.outputs.end() && !re.outputs.contains(std::string("\x01nxt:") + key)) {
      re.outputs[std::string("\x01nxt:") + key] = pit->second;
    }
  }
  // Recheck the state relation on every retained bit. Holes use the reference
  // next-state bit on both sides of this obligation, imposing no equality on
  // eliminated state. Outputs still read the entire arbitrary reference state.
  // A hole held at a constant (narrowed state above) compares against it instead.
  for (const auto& [pkey, bits] : ind_bitblast) {
    const std::string rkey = std::string("\x01nxt:") + pkey;
    auto rit = re.outputs.find(rkey);
    if (rit == re.outputs.end() || ie.outputs.contains(rkey)) {
      continue;
    }
    const auto hit = ind_held_bits.find(pkey);
    auto cat = concat_bit_next(
        bits,
        [&](const std::string& bit) -> const Val* {
          auto it = ie.outputs.find(std::string("\x01nxt:") + bit);
          return it == ie.outputs.end() ? nullptr : &it->second;
        },
        rit->second, hit == ind_held_bits.end() ? nullptr : &hit->second);
    if (!cat || cat->width != rit->second.width) {
      continue;
    }
    for (const auto& b : bits) {
      if (!b.empty()) {
        ie.outputs.erase(std::string("\x01nxt:") + b);
      }
    }
    ie.outputs[rkey] = *cat;
  }

  for (const auto& [name, rv] : re.outputs) {
    if (!name.empty() && (name[0] == '\x03' || name[0] == '\x04')) {
      continue;  // env-gated debug tap / property, never a compare point
    }
    if (bridged_ref_out.count(name)) {
      continue;  // bank-flop next state -> compared via the memory bridge above
    }
    if (bundle_out_ref.count(name) > 0) {
      continue;  // compared via its leaf<->bus bundle point below (MATCHED)
    }
    auto it = ie.outputs.find(name);
    if (it == ie.outputs.end()) {
      res.unmatched_ref.push_back(display_name(name));
      continue;
    }
    if (name.rfind("\x02"
                   "bbox:",
                   0)
        == 0) {
      continue;  // two-sided box presence marker: constant on both sides, never a diff
    }
    // A windowed key compares the narrow next state with the WINDOW of the
    // wide one (the relation the hypothesis assumed); the wide bits outside
    // it reach no obligation of their side.
    Val rcmp = rv;
    Val icmp = it->second;
    if (!state_windows.empty() && name.starts_with("\x01nxt:")) {
      if (auto wit = state_windows.find(std::string_view(name).substr(5)); wit != state_windows.end()) {
        Val& wide = wit->second.wide_side == 0 ? rcmp : icmp;
        if (wide.width == wit->second.w_wide) {
          wide = window_seed(wide, wit->second);
        }
      }
    }
    int w = std::max(rcmp.width, icmp.width);
    cvc5::Term rfit = fit_to(tm, rcmp, w);
    cvc5::Term ifit = fit_to(tm, icmp, w);
    if (cvc5::Term u = fit_x_mask_to(tm, rcmp, w); !u.isNull()) {
      // ref X = don't-care (formal.lec.gold_x=ignore): exclude ref-unknown bits. The
      // shared current-state hypothesis already binds ref X-state to the
      // impl's value, so this masks exactly the ref-side don't-care choices.
      cvc5::Term keep = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {u});
      rfit = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {rfit, keep});
      ifit = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {ifit, keep});
    }
    // An observability-reduced cut compares only the bits it kept tied (see
    // the observability block above); the others are free on one side.
    if (!obs_plan.empty() && name.starts_with("\x01nxt:")) {
      if (auto op = obs_plan.find(std::string_view(name).substr(5)); op != obs_plan.end()) {
        if (op->second.keep.empty()) {
          continue;  // no bit of this cut is observable: nothing to compare
        }
        rfit = extract_kept(tm, rfit, op->second.keep);
        ifit = extract_kept(tm, ifit, op->second.keep);
      }
    }
    cvc5::Term diff = tm.mkTerm(cvc5::Kind::DISTINCT, {rfit, ifit});
    // A valid-qualified payload cut (see above) differs only where a next
    // valid is set (either side's, so a reference X valid the implementation
    // resolves to 1 still compares); the valid is compared exactly on its own.
    if (!vq_valid_of.empty() && name.starts_with("\x01nxt:")) {
      if (auto vq = vq_valid_of.find(std::string_view(name).substr(5)); vq != vq_valid_of.end()) {
        const std::string vnk = std::string("\x01nxt:") + vq->second;
        auto rvn = re.outputs.find(vnk);
        auto ivn = ie.outputs.find(vnk);
        if (rvn != re.outputs.end() && ivn != ie.outputs.end()) {
          const cvc5::Term one = tm.mkBitVector(1, 1);
          cvc5::Term von = tm.mkTerm(cvc5::Kind::OR, {tm.mkTerm(cvc5::Kind::EQUAL, {fit_to(tm, rvn->second, 1), one}),
                                                      tm.mkTerm(cvc5::Kind::EQUAL, {fit_to(tm, ivn->second, 1), one})});
          if (cvc5::Term u = fit_x_mask_to(tm, rvn->second, 1); !u.isNull()) {
            von = tm.mkTerm(cvc5::Kind::OR, {von, tm.mkTerm(cvc5::Kind::EQUAL, {u, one})});
          }
          diff = tm.mkTerm(cvc5::Kind::AND, {von, diff});
        }
      }
    }
    bad = bad.isNull() ? diff : tm.mkTerm(cvc5::Kind::OR, {bad, diff});
    ind_diffs.push_back({display_name(name), diff});
  }
  for (const auto& [name, iv] : ie.outputs) {
    if (!name.empty() && (name[0] == '\x03' || name[0] == '\x04')) {
      continue;  // env-gated debug tap, never a compare point
    }
    if (bridged_impl_out.count(name)) {
      continue;
    }
    if (bundle_out_impl.count(name) > 0) {
      continue;  // consumed by a leaf<->bus bundle point (MATCHED)
    }
    if (!re.outputs.count(name)) {
      res.unmatched_impl.push_back(display_name(name));
    }
  }
  // Leaf<->bus output bundles: one compare point per bundle,
  // concat(leaves, first = MSB) vs the flat bus (see bundle_out_terms).
  for (const auto* b : out_bundles) {
    cvc5::Term rt, it2;
    if (!bundle_out_terms(*b, re, ie, rt, it2)) {
      // A member failed to encode on its side: keep the completeness gate
      // honest (incomplete -> Unknown, never a silent skip).
      (b->flat_in_ref ? res.unmatched_ref : res.unmatched_impl).push_back(display_name(b->base));
      continue;
    }
    cvc5::Term diff = tm.mkTerm(cvc5::Kind::DISTINCT, {rt, it2});
    bad = bad.isNull() ? diff : tm.mkTerm(cvc5::Kind::OR, {bad, diff});
    ind_diffs.push_back({display_name(b->base), diff});
  }
  // ── Valid case split (formal.lec.valid_qualified) ─────────────────────────
  // A qualified payload is read through `v ? s : fresh` on the implementation
  // side only, so a datapath cone downstream of it is no longer the same term
  // on both sides (a mux sits at its leaves), and proving two multiplier
  // networks equal UNDER a free `v` is a hard SAT problem even when the two
  // sides compute the very same products. Split each obligation on the guard
  // valids in its support: it is UNSAT iff every cofactor is (each guard is a
  // free symbol), and in a cofactor the muxes fold away, so a cone both sides
  // compute alike hash-conses to one term and simplifies to `false`. Only
  // obligations with at most kVqSplit guards in their support are split
  // (2^kVqSplit cofactors); the others stay whole.
  if (!vq_guard_terms.empty() && !ind_diffs.empty()) {
    constexpr size_t kVqSplit = 6;
    const absl::flat_hash_set<cvc5::Term> guard_set(vq_guard_terms.begin(), vq_guard_terms.end());
    std::vector<std::pair<std::string, cvc5::Term>> split;
    int n_split = 0, n_cof = 0, n_folded = 0, n_dup = 0;
    absl::flat_hash_set<cvc5::Term> seen_cofactors;
    for (const auto& [dn, dt] : ind_diffs) {
      std::vector<cvc5::Term> support;
      absl::flat_hash_set<cvc5::Term> seen;
      std::vector<cvc5::Term> st{dt};
      while (!st.empty() && support.size() <= kVqSplit) {
        auto t = st.back();
        st.pop_back();
        if (!seen.insert(t).second) {
          continue;
        }
        if (t.getKind() == cvc5::Kind::CONSTANT) {
          if (guard_set.contains(t)) {
            support.push_back(t);
          }
          continue;
        }
        for (size_t i = 0; i < t.getNumChildren(); ++i) {
          st.push_back(t[i]);
        }
      }
      if (support.empty() || support.size() > kVqSplit) {
        split.emplace_back(dn, dt);
        continue;
      }
      ++n_split;
      const cvc5::Term zero = tm.mkBitVector(1, 0);
      const cvc5::Term one = tm.mkBitVector(1, 1);
      bool kept = false;
      for (uint32_t m = 0; m < (1u << support.size()); ++m) {
        std::vector<cvc5::Term> vals;
        vals.reserve(support.size());
        for (size_t i = 0; i < support.size(); ++i) {
          vals.push_back(((m >> i) & 1u) != 0 ? one : zero);
        }
        const cvc5::Term cof = solver.simplify(dt.substitute(support, vals));
        ++n_cof;
        if (cof.isBooleanValue() && !cof.getBooleanValue()) {
          ++n_folded;
          continue;  // both sides are the same term in this case
        }
        // A guard that does not reach this cone leaves two cases with the same
        // (hash-consed) term: proving it once covers both.
        if (!seen_cofactors.insert(cof).second) {
          ++n_dup;
          kept = true;
          continue;
        }
        std::string label = dn + "@v";
        for (size_t i = 0; i < support.size(); ++i) {
          label += ((m >> i) & 1u) != 0 ? '1' : '0';
        }
        split.emplace_back(std::move(label), cof);
        kept = true;
      }
      if (!kept) {
        split.emplace_back(dn, tm.mkFalse());  // every case folded: still one (trivial) compare point
      }
    }
    if (n_split > 0) {
      ind_diffs = std::move(split);
      bad = cvc5::Term{};
      for (const auto& [dn, dt] : ind_diffs) {
        bad = bad.isNull() ? dt : tm.mkTerm(cvc5::Kind::OR, {bad, dt});
      }
      res.detail
          += std::format("; valid case split: {} obligation(s) into {} cofactor(s), {} folded to equal, {} duplicate(s)", n_split, n_cof, n_folded, n_dup);
    }
  }

  // Memory next-state contents: corresponding memories must hold equal contents
  // after the step (DISTINCT over array sort). A memory present on only one side
  // is an unmatched cut — unless it was paired with a flop bank above.
  for (const auto& [key, rmem] : re.next_mem) {
    if (bridged_ref_mem.count(key)) {
      continue;
    }
    auto it = ie.next_mem.find(key);
    if (it == ie.next_mem.end()) {
      res.unmatched_ref.push_back("mem:" + display_name(key));
      continue;
    }
    // A literal X may be filled only on the reference side. Require the
    // complete alternate array term, including write ordering, all masks,
    // addresses and reset, to be identical to the implementation's.
    if (const auto filled = re.filled_next_mem.find(key); rmem != it->second && filled != re.filled_next_mem.end() && filled->second == it->second) {
      res.detail += "; matched reference memory fill " + display_name(key);
      continue;
    }
    if (rmem == it->second) {
      // Literally the same (hash-consed) term — e.g. a persistent array with no
      // writer on either side, where both a_next ARE the shared a_cur symbol.
      // ABC cannot touch an array sort, so without this the trivially-equal cut
      // sat in the residue and dragged the whole def onto cvc5's array theory.
      //
      // It is a PROOF, not a skip: record the key so the forwarding-read dout
      // merges that require `mem_proven` still fire. Dropping the cut without
      // this left `needs_array` merges permanently rejected, and every cone
      // downstream of the memory read stayed Unknown.
      mem_equal_terms.insert(key);
      continue;
    }
    cvc5::Term diff = tm.mkTerm(cvc5::Kind::DISTINCT, {rmem, it->second});
    bad = bad.isNull() ? diff : tm.mkTerm(cvc5::Kind::OR, {bad, diff});
    mem_key_of[ind_diffs.size()] = key;  // raw key (display_name mangles it) for the port decomposition
    ind_diffs.push_back({"mem:" + display_name(key), diff});
  }
  for (const auto& [key, imem] : ie.next_mem) {
    if (bridged_impl_mem.count(key)) {
      continue;
    }
    if (!re.next_mem.count(key)) {
      res.unmatched_impl.push_back("mem:" + display_name(key));
    }
  }

  // ── Memory port decomposition (formal.lec.cones) ────────────────────────────────
  // A memory's next-state cut is an ARRAY equality, the one obligation a
  // bit-level engine cannot touch and the single most expensive query in a
  // register-file design (a 32x64 regfile costs cvc5 ~27s). But the next-state
  // array is a chain
  //   a[k+1] = store(a[k], addr[k], (~wmask[k] & select(a[k],addr[k])) | (wmask[k] & din[k]))
  // over the SHARED current-contents symbol, so if every write port's (addr,
  // wmask, din) agrees across the designs, the two chains are the same function
  // of the same array -- by induction, no array reasoning needed. That replaces
  // one array query with a handful of bit-vector cones.
  //
  // The pairing between the two sides' ports is what makes this sound. Ports are
  // paired POSITIONALLY first; if that fails, by matching cone digests (a
  // front-end that reordered ports still matches, and the digest finds the
  // permutation for free). A PERMUTED pairing additionally needs the write ports
  // to be collision-free -- two enabled writes to one address in a cycle make the
  // chain order-sensitive, so a permutation would not preserve it. `mem_ports`
  // returns the sub-obligations; if EVERY one proves, the parent array cut is
  // discharged.
  struct Sub_obligation {
    size_t parent;  // index into ind_diffs this helps discharge
    cvc5::Term term;
    std::string label;
    // A SAT port obligation is a real write-logic difference, so it may refute
    // the parent. A bulk-update obligation is only SUFFICIENT for array
    // equality, never necessary (a bulk write of the value the array already
    // holds is invisible), so a SAT one must degrade to Unknown, never refute.
    bool can_refute = true;
  };
  // Whole-array bulk update: `a_next_base = cond ? from_bus(bus) : a_cur`, with
  // an optional reset arm on top. Equal `cond` plus equal `bus` under `cond`
  // (and likewise for the reset arm) makes the two bases the same function of
  // the same a_cur -- bit-vector obligations for what is otherwise the array
  // theory. This is also what keeps the per-port route below SOUND on such a
  // memory: equal write ports do not imply equal next-state when the BASE the
  // ports store onto is not the shared a_cur.
  auto mem_whole_subs = [&](const std::string& key, size_t parent, std::vector<Sub_obligation>& out, bool& present) -> bool {
    auto rh = re.mem_whole.find(key);
    auto ih = ie.mem_whole.find(key);
    present = rh != re.mem_whole.end() || ih != ie.mem_whole.end();
    if (!present) {
      return true;  // a plain memory: nothing to add, the port route stands alone
    }
    if (rh == re.mem_whole.end() || ih == ie.mem_whole.end()) {
      // One front end modeled this array as ONE bulk `q <= d` and the other as
      // per-entry write ports. Not decomposable, and worth naming: the array cut
      // that remains is a real cross-model comparison, not a missing feature.
      if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
        std::fprintf(stderr, "[LEC_CONE] memcut %-24s bulk update on %s side only\n", key.c_str(), rh != re.mem_whole.end() ? "REF" : "IMPL");
      }
      return false;
    }
    const auto& a = rh->second;
    const auto& b = ih->second;
    // A per-port memory with a reset arm carries a record with NO bus (the
    // reset is the only whole-array arm); both sides must agree on which arms
    // exist before any of them is compared.
    if (!a.exact || !b.exact || a.bus.isNull() != b.bus.isNull() || a.reset.isNull() != b.reset.isNull()) {
      return false;
    }
    if (!a.bus.isNull() && a.bus.getSort() != b.bus.getSort()) {
      return false;
    }
    auto add_arm = [&](const cvc5::Term& ca, const cvc5::Term& cb, const cvc5::Term& da, const cvc5::Term& db, std::string_view tag) {
      if (!(ca == cb)) {  // identical Terms are hash-consed: skip the trivially-UNSAT cone
        out.push_back({parent, tm.mkTerm(cvc5::Kind::DISTINCT, {ca, cb}), key + ":" + std::string(tag) + ".cond", false});
      }
      cvc5::Term d = tm.mkTerm(cvc5::Kind::DISTINCT, {da, db});
      out.push_back({parent, ca.isNull() || ca == tm.mkTrue() ? d : tm.mkTerm(cvc5::Kind::AND, {ca, d}), key + ":" + std::string(tag) + ".bus", false});
    };
    if (!a.bus.isNull()) {
      add_arm(a.cond, b.cond, a.bus, b.bus, "whole");
    }
    if (!a.reset.isNull()) {
      if (a.init.getSort() != b.init.getSort()) {
        return false;
      }
      add_arm(a.reset, b.reset, a.init, b.init, "wholerst");
    }
    return true;
  };
  // Why a memory cut could not be decomposed, for LHD_LEC_CONE_LOG. An array cut
  // left whole is the single most expensive obligation in the run, so when one
  // shows up in the residue the first question is always which precondition
  // failed.
  auto cone_log = [](const std::string& key, std::string_view why) {
    if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
      std::fprintf(stderr, "[LEC_CONE] memcut %-24s NOT decomposed: %s\n", key.c_str(), std::string(why).c_str());
    }
  };
  auto mem_port_subs = [&](const std::string& key, size_t parent, std::vector<Sub_obligation>& out) -> bool {
    std::vector<Sub_obligation> pre;
    bool whole_present = false;
    if (!mem_whole_subs(key, parent, pre, whole_present)) {
      cone_log(key, "bulk-update record missing/inexact on one side");
      return false;
    }
    auto rw = re.mem_wr.find(key);
    auto iw = ie.mem_wr.find(key);
    if (rw != re.mem_wr.end() && iw != ie.mem_wr.end() && rw->second.size() != iw->second.size()) {
      // SAT optimization can merge exclusive writes. Compare the ordered write
      // chains at an arbitrary address instead of requiring positional ports.
      // Equality for every probe address and initial word implies array equality;
      // the shared free word is an overapproximation of either bulk-update base.
      const auto& rp = rw->second;
      const auto& ip = iw->second;
      if (!rp.empty() && !ip.empty() && rp.size() + ip.size() <= 64) {
        const auto address_sort = rp.front().addr.getSort();
        const auto word_sort = rp.front().din.getSort();
        auto compatible = [&](const auto& ports) {
          return std::ranges::all_of(
              ports, [&](const auto& p) { return p.addr.getSort() == address_sort && p.din.getSort() == word_sort && p.wmask.getSort() == word_sort; });
        };
        if (compatible(rp) && compatible(ip)) {
          const auto address = tm.mkConst(address_sort, "lec_mem_probe_addr:" + key);
          const auto initial = tm.mkConst(word_sort, "lec_mem_probe_word:" + key);
          auto fold = [&](const auto& ports) {
            auto word = initial;
            for (const auto& p : ports) {
              const auto keep = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {word, tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {p.wmask})});
              const auto data = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {p.din, p.wmask});
              word = tm.mkTerm(cvc5::Kind::ITE, {tm.mkTerm(cvc5::Kind::EQUAL, {address, p.addr}), tm.mkTerm(cvc5::Kind::BITVECTOR_OR, {keep, data}), word});
            }
            return word;
          };
          out.insert(out.end(), pre.begin(), pre.end());
          out.push_back({parent, tm.mkTerm(cvc5::Kind::DISTINCT, {fold(rp), fold(ip)}), key + ":write_chain", false});
          return true;
        }
      }
      cone_log(key, "write-port counts differ and chains exceed the probe budget or have incompatible sorts");
    }
    if (rw == re.mem_wr.end() || iw == ie.mem_wr.end() || rw->second.size() != iw->second.size() || rw->second.empty()) {
      // The bulk-update obligations discharge the cut ONLY when they are the
      // whole next-state function -- i.e. NEITHER side layers write ports on
      // top. encode.cpp explicitly supports a whole-array that also has ports
      // ("per-port writes below, STORE on top"), and there the bulk record says
      // nothing about them: accepting it when the two sides' port counts merely
      // DIFFER would prove equivalence for two designs whose extra write port
      // is exactly what differs (a false PROVEN).
      const bool ref_no_ports = rw == re.mem_wr.end() || rw->second.empty();
      const bool impl_no_ports = iw == ie.mem_wr.end() || iw->second.empty();
      if (!whole_present || pre.empty() || !ref_no_ports || !impl_no_ports) {
        cone_log(key, !whole_present ? "no write ports and no bulk update"
                      : pre.empty()  ? "bulk update present but no obligation built"
                                     : "bulk update with UNPAIRED write ports on top");
        return false;
      }
      out.insert(out.end(), pre.begin(), pre.end());
      return true;
    }
    const auto& rp = rw->second;
    const auto& ip = iw->second;

    // Pair the ports: identity first, else match by cone digest.
    std::vector<size_t> pair_of(rp.size());
    bool permuted = false;
    std::optional<Cone_digests> digest;  // on first use, for all ports
    auto port_digest = [&](const Encoded::Mem_wr_port& p) {
      if (!digest) {
        std::vector<cvc5::Term> roots;
        for (const auto* ports : {&rp, &ip}) {
          for (const auto& port : *ports) {
            roots.insert(roots.end(), {port.addr, port.wmask, port.din});
          }
        }
        digest.emplace(roots);
      }
      const std::string a = (*digest)(p.addr), m = (*digest)(p.wmask), d = (*digest)(p.din);
      return a.empty() || m.empty() || d.empty() ? std::string{} : a + "|" + m + "|" + d;
    };
    bool identity_ok = true;
    for (size_t k = 0; k < rp.size() && identity_ok; ++k) {
      identity_ok
          = rp[k].addr.getSort() == ip[k].addr.getSort() && rp[k].din.getSort() == ip[k].din.getSort() && rp[k].wmask.getSort() == ip[k].wmask.getSort();
    }
    // Constant-address writes (a reg array written one entry per port, as a
    // loop unrolls or as Verilog spells it) pair by address, not by position:
    // two front ends may emit the same entries in opposite order (Verilog
    // 63..0 vs a Pyrope `for e in 0..<64`), and positional pairing then
    // compares entry 63 against entry 0 on every port. When EVERY port on both
    // sides has a distinct constant address, the writes commute (no two can
    // hit one word), so reordering is sound and needs no collision obligation.
    auto const_addr_pairing = [&]() -> bool {
      if (!identity_ok || rp.size() != ip.size()) {
        return false;
      }
      bool positional_same = true;
      for (size_t k = 0; k < rp.size() && positional_same; ++k) {
        positional_same = rp[k].addr == ip[k].addr;
      }
      if (positional_same) {
        return false;  // already aligned: the plain identity pairing is exact
      }
      auto const_key = [&](const cvc5::Term& t) {
        const auto v = solver.simplify(t);  // folds extract/zero_extend of literals
        return v.isBitVectorValue() ? v.getBitVectorValue(2) : std::string{};
      };
      absl::flat_hash_map<std::string, size_t> impl_at;
      for (size_t k = 0; k < ip.size(); ++k) {
        const std::string c = const_key(ip[k].addr);
        if (c.empty() || !impl_at.emplace(c, k).second) {
          return false;  // non-constant or duplicated address: order matters
        }
      }
      std::vector<size_t> map(rp.size());
      absl::flat_hash_set<std::string> ref_seen;
      for (size_t k = 0; k < rp.size(); ++k) {
        const std::string c = const_key(rp[k].addr);
        const auto it = c.empty() ? impl_at.end() : impl_at.find(c);
        if (it == impl_at.end() || !ref_seen.insert(c).second) {
          return false;
        }
        map[k] = it->second;
      }
      pair_of = std::move(map);  // `permuted` stays false: distinct constants never collide
      return true;
    };
    if (const_addr_pairing()) {
      // pair_of is set by the lambda.
    } else if (identity_ok) {
      for (size_t k = 0; k < rp.size(); ++k) {
        pair_of[k] = k;
      }
    } else {
      absl::flat_hash_map<std::string, std::vector<size_t>> by_dig;
      for (size_t k = 0; k < ip.size(); ++k) {
        const std::string d = port_digest(ip[k]);
        if (d.empty()) {
          return false;
        }
        by_dig[d].push_back(k);
      }
      for (size_t k = 0; k < rp.size(); ++k) {
        const std::string d = port_digest(rp[k]);
        auto it = d.empty() ? by_dig.end() : by_dig.find(d);
        if (it == by_dig.end() || it->second.empty()) {
          return false;  // no structural counterpart: leave the array cut to cvc5
        }
        pair_of[k] = it->second.back();
        it->second.pop_back();
        permuted = permuted || pair_of[k] != k;
      }
    }

    std::vector<Sub_obligation> subs;
    for (size_t k = 0; k < rp.size(); ++k) {
      const auto& a = rp[k];
      const auto& b = ip[pair_of[k]];
      if (a.addr.getSort() != b.addr.getSort() || a.din.getSort() != b.din.getSort() || a.wmask.getSort() != b.wmask.getSort()) {
        return false;
      }
      const std::string tag = key + ":wr" + std::to_string(k);
      // Hash-consed identical terms are already a proof.  Do not send thousands
      // of trivially-false port miters through ABC: a flattened whole-array
      // assignment can expose one constant-address write per element (352 in
      // XiangShan RenameBuffer), and those no-op obligations can consume the
      // complete cone deadline before the differing data cones are attempted.
      if (a.addr != b.addr) {
        subs.push_back({parent, tm.mkTerm(cvc5::Kind::DISTINCT, {a.addr, b.addr}), tag + ".addr"});
      }
      if (a.wmask != b.wmask) {
        subs.push_back({parent, tm.mkTerm(cvc5::Kind::DISTINCT, {a.wmask, b.wmask}), tag + ".wmask"});
      }
      // Data under a disabled mask bit is a don't-care: STORE keeps the old
      // array bit there. Front ends routinely produce different disabled data
      // cones (one preserves the source expression, another fills/extends it),
      // so comparing raw din makes an equivalent memory look different and
      // sends the whole ARRAY equality to cvc5. Together with the separately
      // proven wmask equality, equality of the masked data is exactly the
      // condition needed for both STORE updates to match.
      const auto a_data = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {a.wmask, a.din});
      const auto b_data = tm.mkTerm(cvc5::Kind::BITVECTOR_AND, {b.wmask, b.din});
      if (a_data != b_data) {
        subs.push_back({parent, tm.mkTerm(cvc5::Kind::DISTINCT, {a_data, b_data}), tag + ".din"});
      }
    }
    if (permuted) {
      // Reordering write ports only preserves the chain when no two enabled
      // writes can target one address in the same cycle. Discharge that here
      // (bit-level) rather than assume it.
      for (size_t k = 0; k < rp.size(); ++k) {
        for (size_t j = k + 1; j < rp.size(); ++j) {
          if (rp[k].addr.getSort() != rp[j].addr.getSort()) {
            return false;
          }
          cvc5::Term same_addr = tm.mkTerm(cvc5::Kind::EQUAL, {rp[k].addr, rp[j].addr});
          cvc5::Term zero_k = tm.mkBitVector(rp[k].wmask.getSort().getBitVectorSize(), 0);
          cvc5::Term zero_j = tm.mkBitVector(rp[j].wmask.getSort().getBitVectorSize(), 0);
          cvc5::Term both_en
              = tm.mkTerm(cvc5::Kind::AND, {tm.mkTerm(cvc5::Kind::DISTINCT, {rp[k].wmask, zero_k}), tm.mkTerm(cvc5::Kind::DISTINCT, {rp[j].wmask, zero_j})});
          // can_refute=false: a SAT collision means only that the PERMUTED
          // pairing assumption does not hold, never that the two designs' write
          // logic differs. Refuting the parent on it points a user debugging two
          // equivalent designs at a memory that has no mismatch.
          subs.push_back({parent, tm.mkTerm(cvc5::Kind::AND, {same_addr, both_en}), key + ":collision" + std::to_string(k) + "v" + std::to_string(j), false});
        }
      }
    }
    if (pre.empty() && subs.empty()) {
      // Keep the parent in `subs_of`: an empty obligation set means the port
      // chains are identical, but omitting the parent would send its ARRAY cut
      // down the unsupported direct-cone path instead of discharging it.
      subs.push_back({parent, tm.mkFalse(), key + ":identical"});
    }
    out.insert(out.end(), pre.begin(), pre.end());  // the bulk-update base, when this is a whole-array
    out.insert(out.end(), subs.begin(), subs.end());
    return true;
  };

  // ── Register-cone decomposition (formal.lec.cones): subtract what ABC can prove ───
  // Cutting at name-matched registers turns the step obligation into one
  // independent combinational miter per compare point (the classic
  // register-correspondence decomposition). Each cut's diff TERM already IS its
  // cone -- the term's free-variable support is exactly the cone boundary
  // (shared state, shared inputs, memory douts) -- so it can go straight to a
  // bit-level engine without re-slicing the LGraph.
  //
  // ABC is used ONLY to SUBTRACT: a proven cut is dropped from `bad` and from
  // the per-cut sweep below, because an OR is UNSAT iff every disjunct is. A
  // cut ABC refutes or gives up on stays in the obligation untouched, so cvc5
  // still owns every verdict and every witness. That asymmetry is what makes
  // the pass unable to change a verdict it should not: the worst an ABC bug can
  // do is leave work for cvc5 -- except a false Proven, which is exactly what
  // cone_abc_test pins against cvc5 itself.
  // Does this miter cut any STATE? A next-state/memory compare point (display
  // names "nxt:"/"mem:") means the step starts from an ARBITRARY equal state.
  // Taken BEFORE the cone pass below prunes the cuts it proves: a discharged
  // `nxt:last` still means a diverging OUTPUT was computed from an arbitrary
  // `last`, which may be unreachable (suggestions6 1.6: engine=ind REFUTED an
  // equivalent one-hot arbiter from last=0 once ABC had proven the state cut).
  if (!bridges.empty()) {
    auto definitions = re.equalities;
    definitions.insert(definitions.end(), ie.equalities.begin(), ie.equalities.end());
    std::vector<cvc5::Term> obligations;
    obligations.reserve(ind_diffs.size());
    for (const auto& [name, term] : ind_diffs) {
      (void)name;
      obligations.push_back(term);
    }
    const auto expanded = expand_cone_definitions(tm, definitions, obligations);
    for (size_t i = 0; i < ind_diffs.size(); ++i) {
      ind_diffs[i].second = expanded[i];
    }
  }
  const bool ind_has_state_cut = std::any_of(ind_diffs.begin(), ind_diffs.end(), [](const auto& d) {
    return !d.first.empty() && (d.first[0] == '\x01' || d.first.starts_with("nxt:") || d.first.starts_with("mem:"));
  });
  int cones_proven = 0;
  std::string cones_note;
  // An allowance already spent (formal.work_budget, the shared work_clock) runs
  // no cone pass either: the ABC pre-pass is work too, and proving cuts after
  // the budget is gone would make the verdict depend on what ran before it.
  const bool allowance_spent = opts._work_end != livehd::work_clock::time_point{} && livehd::work_clock::now() >= opts._work_end;
  if (lec_cones_try(opts.cones) && !ind_diffs.empty() && opts._split_values.empty() && !allowance_spent) {
    const auto t0 = livehd::work_clock::now();
    // The cvc5 slices of this pass run under a deadline carved out of formal.work_budget. A cone the deadline cuts off simply stays
    // with the parent solver.
    const int64_t cone_deadline_ms = opts.work_budget > 0 ? std::max<int64_t>(1000, static_cast<int64_t>(opts.work_budget) * 250) : 60000;
    // ...and it is an ABSOLUTE budget for the WHOLE pass, not a per-call one: each round getting the full `cone_deadline_ms` would
    // let the pre-pass spend most of formal.work_budget before the parent solver is asked anything.
    auto cone_budget_left = [&]() -> int64_t {
      const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(livehd::work_clock::now() - t0).count();
      return std::max<int64_t>(1, cone_deadline_ms - spent);
    };
    // Cache lookup first: a cone obligation is self-contained, so its structural
    // digest is a complete key — the same digest is literally the same formula,
    // and a PROVEN transfers with no re-proof. This is what makes lec
    // INCREMENTAL: edit one pipeline stage and only the cones whose logic
    // actually moved come back with a new digest; the rest hit the cache.
    // Digests are computed here (cheap, one DAG walk) so a hit costs no fork.
    std::vector<cvc5::Term> cut_terms;
    std::ranges::transform(ind_diffs, std::back_inserter(cut_terms), [](const auto& cut) { return cut.second; });
    Cone_digests digest_of(cut_terms, Cone_digests::Numbers::shared);
    std::vector<std::string> digests(ind_diffs.size());
    std::vector<Cone_verdict> verdicts(ind_diffs.size(), Cone_verdict::Unknown);
    std::vector<Cone_stats> per_cut(ind_diffs.size());
    std::vector<bool> cached(ind_diffs.size(), false);
    int cache_hits = 0;
    for (size_t i = 0; i < ind_diffs.size(); ++i) {
      digests[i] = digest_of(ind_diffs[i].second);
      if (!digests[i].empty() && opts._cone_cache && opts._cone_cache->contains(digests[i])) {
        verdicts[i] = Cone_verdict::Proven;
        cached[i] = true;
        ++cache_hits;
      }
    }

    // Memory cuts: swap the array obligation for per-write-port bit-vector ones.
    std::vector<Sub_obligation> subs;
    absl::flat_hash_map<size_t, std::vector<size_t>> subs_of;  // parent -> indices into `subs`
    for (size_t i = 0; i < ind_diffs.size(); ++i) {
      if (cached[i] || !ind_diffs[i].first.starts_with("mem:")) {
        continue;
      }
      const size_t before = subs.size();
      if (mem_port_subs(mem_key_of[i], i, subs)) {
        for (size_t k = before; k < subs.size(); ++k) {
          subs_of[i].push_back(k);
        }
      }
    }

    // Read-port merge candidates: two douts that read the SHARED committed array
    // at provably equal addresses MUST hold equal values. ABC sees a dout as a
    // free input (it cannot see the select tie cvc5 asserts), so without this
    // every cone downstream of a memory read is SAT for it. Proving the address
    // pair equal DISCHARGES the merge; only then may the two symbols share
    // inputs (speculative reduction).
    struct Merge_cand {
      cvc5::Term to_dout, from_dout;
      size_t obligation;  // index into `merge_obl`, or max() when the address Terms are identical
      bool needs_array;   // a forwarding read: also needs the arrays proven equal
      std::string mem_key;
      bool conditional = true;  // retain read-coherence premises for the targeted matching routes
    };
    std::vector<cvc5::Term> merge_obl;
    std::vector<Merge_cand> merge_cands;
    for (const auto& [key, rrd] : re.mem_rd) {
      auto it = ie.mem_rd.find(key);
      if (it == ie.mem_rd.end()) {
        continue;
      }
      const auto& ird = it->second;
      // Front ends need not materialize the same NUMBER of async read ports.
      // Re-reading generated Pyrope commonly duplicates a constant-index read
      // that the direct Verilog path shared (TraceBuffer: 59 vs 62). All reads
      // of the same array at the same address nevertheless return one value.
      // First coalesce every exactly-equal address group onto one REF symbol;
      // this also joins duplicate ports within either side. No solver premise
      // is needed because equal cvc5 Terms are the same address expression.
      std::vector<bool> ref_grouped(rrd.size(), false);
      for (size_t r = 0; r < rrd.size(); ++r) {
        if (ref_grouped[r]) {
          continue;
        }
        const auto& canonical = rrd[r];
        // ONE scan of `ird`: `crosses` (any same-address partner on the impl
        // side is what makes this group worth forming) and the mergeable
        // partners come from the same walk.
        bool crosses = false;
        std::vector<size_t> cross;  // indices into `ird`
        for (size_t bi = 0; bi < ird.size(); ++bi) {
          const auto& b = ird[bi];
          if (canonical.addr != b.addr || canonical.dout.getSort() != b.dout.getSort()) {
            continue;
          }
          crosses = true;
          if (canonical.dout != b.dout && canonical.from_shared_cur == b.from_shared_cur) {
            cross.push_back(bi);
          }
        }
        if (!crosses) {
          continue;
        }
        for (size_t j = r + 1; j < rrd.size(); ++j) {
          const auto& a = rrd[j];
          if (canonical.addr == a.addr && canonical.dout.getSort() == a.dout.getSort() && canonical.from_shared_cur && a.from_shared_cur) {
            ref_grouped[j] = true;
            if (a.dout != canonical.dout) {
              merge_cands.push_back({canonical.dout, a.dout, std::numeric_limits<size_t>::max(), false, key});
            }
          }
        }
        for (size_t bi : cross) {
          const auto& b = ird[bi];
          merge_cands.push_back({canonical.dout, b.dout, std::numeric_limits<size_t>::max(), !(canonical.from_shared_cur && b.from_shared_cur), key});
        }
      }

      // Port positions need not correspond, even when counts agree. Group
      // duplicate addresses first, then prove the modest cross-product of
      // distinct addresses. Large generated memories often repeat the same
      // few reads thousands of times; counting ports would miss this route.
      constexpr size_t kMaxCrossAddressProofs = 4096;
      auto address_groups = [](const std::vector<Encoded::Mem_rd_port>& ports) {
        std::vector<std::vector<size_t>> groups;
        std::unordered_map<cvc5::Term, size_t> from_shared, from_forwarded;
        for (size_t k = 0; k < ports.size(); ++k) {
          auto& index = ports[k].from_shared_cur ? from_shared : from_forwarded;
          auto [group_it, inserted] = index.emplace(ports[k].addr, groups.size());
          if (inserted) {
            groups.emplace_back();
          }
          groups[group_it->second].push_back(k);
        }
        return groups;
      };
      const auto ref_addr_groups = address_groups(rrd);
      const auto impl_addr_groups = address_groups(ird);
      if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
        std::fprintf(stderr, "[LEC_CONE] %s read addresses: %zu/%zu groups from %zu/%zu ports\n", key.c_str(), ref_addr_groups.size(), impl_addr_groups.size(),
                     rrd.size(), ird.size());
      }
      // Exhaustive address probes are only candidates for an unconditional
      // merge. Unproved cross-pairs otherwise add irrelevant array relations to
      // every wide output slice. Loop-invariant — it reads only the port COUNTS.
      const bool was_small_unequal = rrd.size() != ird.size() && rrd.size() * ird.size() <= kMaxCrossAddressProofs;
      if (ref_addr_groups.size() * impl_addr_groups.size() <= kMaxCrossAddressProofs) {
        for (const auto& ag : ref_addr_groups) {
          const auto& a = rrd[ag.front()];
          for (const auto& bg : impl_addr_groups) {
            const auto& b = ird[bg.front()];
            if (a.addr == b.addr || a.dout == b.dout || a.addr.getSort() != b.addr.getSort() || a.dout.getSort() != b.dout.getSort()
                || a.from_shared_cur != b.from_shared_cur) {
              continue;
            }
            const size_t obligation = merge_obl.size();
            merge_obl.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {a.addr, b.addr}));
            auto add_group_merge = [&](const Encoded::Mem_rd_port& port) {
              if (a.dout != port.dout && a.dout.getSort() == port.dout.getSort()) {
                merge_cands.push_back({a.dout, port.dout, obligation, !a.from_shared_cur, key, was_small_unequal});
              }
            };
            for (size_t k = 1; k < ag.size(); ++k) {
              add_group_merge(rrd[ag[k]]);
            }
            for (size_t k : bg) {
              add_group_merge(ird[k]);
            }
          }
        }
      } else if (rrd.size() != ird.size()) {
        // Large unequal sets use structural address digests to keep candidate
        // generation linear. The digest is only an index, never a premise: a
        // collision creates an address obligation that simply will not prove.
        struct Digest_group {
          std::vector<size_t> ref;
          std::vector<size_t> impl;
        };
        std::vector<cvc5::Term> addresses;
        for (const auto* ports : {&rrd, &ird}) {
          std::ranges::transform(*ports, std::back_inserter(addresses), &Encoded::Mem_rd_port::addr);
        }
        Cone_digests address_digest(addresses);
        absl::flat_hash_map<std::string, Digest_group> by_addr_digest;
        auto add_digest_port = [&](const Encoded::Mem_rd_port& p, size_t ix, bool is_ref) {
          const std::string digest = address_digest(p.addr);
          if (digest.empty()) {
            return;
          }
          const std::string group_key = digest + (p.from_shared_cur ? ":shared" : ":forwarded");
          auto& group = by_addr_digest[group_key];
          (is_ref ? group.ref : group.impl).push_back(ix);
        };
        for (size_t k = 0; k < rrd.size(); ++k) {
          add_digest_port(rrd[k], k, true);
        }
        for (size_t k = 0; k < ird.size(); ++k) {
          add_digest_port(ird[k], k, false);
        }
        for (const auto& item : by_addr_digest) {
          const auto& group = item.second;
          if (group.ref.empty() || group.impl.empty()) {
            continue;
          }
          const auto& canonical = rrd[group.ref.front()];
          auto add_proven_addr_merge = [&](const Encoded::Mem_rd_port& p) {
            if (canonical.dout == p.dout || canonical.addr == p.addr || canonical.addr.getSort() != p.addr.getSort()
                || canonical.dout.getSort() != p.dout.getSort() || canonical.from_shared_cur != p.from_shared_cur) {
              return;
            }
            merge_cands.push_back({canonical.dout, p.dout, merge_obl.size(), !(canonical.from_shared_cur && p.from_shared_cur), key});
            merge_obl.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {canonical.addr, p.addr}));
          };
          for (size_t k = 1; k < group.ref.size(); ++k) {
            add_proven_addr_merge(rrd[group.ref[k]]);
          }
          for (size_t k : group.impl) {
            add_proven_addr_merge(ird[k]);
          }
        }
      }

      // When counts agree, retain the positional proof route for equivalent
      // but non-identical address cones. Exact groups above already cover the
      // common case and are deliberately allowed when counts differ.
      if (ird.size() == rrd.size()) {
        for (size_t k = 0; k < rrd.size(); ++k) {
          const auto& a = rrd[k];
          const auto& b = ird[k];
          if (a.addr == b.addr || a.dout == b.dout || a.addr.getSort() != b.addr.getSort() || a.dout.getSort() != b.dout.getSort()
              || a.from_shared_cur != b.from_shared_cur) {
            continue;
          }
          // Two ways the douts are justified equal, both needing equal addresses:
          //   - both read the SHARED committed contents (fwd==0): immediate; or
          //   - both read their OWN next-state array, but those arrays were just
          //     proven equal by the port decomposition (a forwarding read).
          // `needs_array` records which, and is checked after round 1.
          merge_cands.push_back({a.dout, b.dout, merge_obl.size(), !(a.from_shared_cur && b.from_shared_cur), key});
          merge_obl.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {a.addr, b.addr}));
        }
      }
    }

    // Address equalities are prerequisites for memory-data induction, so prove
    // them before either memory or ordinary output cones.  They are small and
    // independent; a hard output must not starve them.
    std::vector<Cone_stats> addr_stats;
    std::vector<Cone_verdict> addr_v = abc_prove_unsat_batch(merge_obl, opts.conelimit, batch_budget_left(), &addr_stats);

    // Exact-address reads of the shared current array need no proof premise:
    // both encoders read the same matched-state symbol with the same address
    // term.  Make those correspondences available to the FIRST memory-port
    // solve.  Large whole-array updates (RenameBuffer has 352 writes) otherwise
    // spend the entire cone budget proving write data while treating thousands
    // of already-corresponding douts as unrelated inputs, and the useful retry
    // never gets a turn.  Forwarding reads and non-identical addresses remain
    // excluded until their array/address obligations discharge below.
    Cone_merge_map initial_shared_merge;
    for (const auto& c : merge_cands) {
      const bool addr_ok = c.obligation == std::numeric_limits<size_t>::max() || addr_v[c.obligation] == Cone_verdict::Proven;
      if (addr_ok && !c.needs_array) {
        initial_shared_merge.emplace(c.from_dout, c.to_dout);
      }
    }

    // Rebuild a term DAG after replacing discharged read symbols with their
    // representatives.  cvc5 hash-conses the rebuilt terms, so equality after
    // this rewrite is an exact structural proof (unlike a digest comparison).
    // Keep one memo across every port: the 352 RenameBuffer data slices share a
    // very large producer DAG, and walking that DAG once is the entire win.
    std::unordered_map<cvc5::Term, cvc5::Term> exact_rewrite_memo;
    size_t exact_slice_rewrites = 0;
    auto bitvector_constant = [](cvc5::Term t) -> std::optional<uint64_t> {
      while (t.getKind() == cvc5::Kind::BITVECTOR_ZERO_EXTEND && t.getNumChildren() == 1) {
        t = t[0];
      }
      if (t.getKind() != cvc5::Kind::CONST_BITVECTOR) {
        return std::nullopt;
      }
      const std::string bits = t.getBitVectorValue(2);
      uint64_t value = 0;
      for (const char bit : bits) {
        if (bit != '0' && bit != '1') {
          return std::nullopt;
        }
        if (value > (std::numeric_limits<uint64_t>::max() >> 1U)) {
          return std::nullopt;
        }
        value = (value << 1U) | static_cast<uint64_t>(bit - '0');
      }
      return value;
    };
    struct Slice_key {
      cvc5::Term term;
      uint32_t hi;
      uint32_t lo;
      bool operator==(const Slice_key&) const = default;
    };
    struct Slice_hash {
      size_t operator()(const Slice_key& key) const {
        size_t h = std::hash<cvc5::Term>{}(key.term);
        h ^= static_cast<size_t>(key.hi) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
        h ^= static_cast<size_t>(key.lo) + 0x85ebca6bU + (h << 6U) + (h >> 2U);
        return h;
      }
    };
    std::unordered_map<Slice_key, cvc5::Term, Slice_hash> slice_memo;
    // Normalize slices bottom-up. Deep gate cones must not consume the worker's
    // native stack, including when the portfolio forks on a scheduler thread.
    struct Slice_work {
      Slice_key key;
      std::vector<Slice_key> children;
      cvc5::Kind op = cvc5::Kind::NULL_TERM;
    };
    auto plan_slice = [&](Slice_work& work) -> cvc5::Term {
      const auto& [base, hi, lo] = work.key;
      const auto width = base.getSort().getBitVectorSize();
      if (lo == 0 && hi + 1 == width) {
        return base;
      }
      const auto kind = base.getKind();
      if (kind == cvc5::Kind::BITVECTOR_CONCAT) {
        uint32_t lsb = 0;
        for (size_t n = base.getNumChildren(); n-- > 0;) {
          const auto child_width = base[n].getSort().getBitVectorSize();
          if (lo >= lsb && hi < lsb + child_width) {
            work.children.push_back({base[n], hi - lsb, lo - lsb});
            return {};
          }
          lsb += child_width;
        }
      } else if (kind == cvc5::Kind::BITVECTOR_ZERO_EXTEND) {
        const auto child_width = base[0].getSort().getBitVectorSize();
        if (hi < child_width) {
          work.children.push_back({base[0], hi, lo});
          return {};
        }
        if (lo >= child_width) {
          return tm.mkBitVector(hi - lo + 1, 0);
        }
      } else if (kind == cvc5::Kind::BITVECTOR_LSHR) {
        if (const auto shift = bitvector_constant(base[1])) {
          if (*shift < width && hi < width - *shift) {
            const auto off = static_cast<uint32_t>(*shift);
            work.children.push_back({base[0], hi + off, lo + off});
            return {};
          }
          if (*shift >= width || lo >= width - *shift) {
            return tm.mkBitVector(hi - lo + 1, 0);
          }
        }
      } else if (kind == cvc5::Kind::BITVECTOR_EXTRACT) {
        const auto offset = static_cast<uint32_t>(std::stoul(base.getOp()[1].toString()));
        work.children.push_back({base[0], hi + offset, lo + offset});
        return {};
      } else if (kind == cvc5::Kind::BITVECTOR_AND || kind == cvc5::Kind::BITVECTOR_OR || kind == cvc5::Kind::BITVECTOR_XOR || kind == cvc5::Kind::BITVECTOR_NOT
                 || kind == cvc5::Kind::ITE) {
        work.op = kind;
        for (size_t i = kind == cvc5::Kind::ITE ? 1 : 0; i < base.getNumChildren(); ++i) {
          work.children.push_back({base[i], hi, lo});
        }
        return {};
      }
      return tm.mkTerm(tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {hi, lo}), {base});
    };
    auto slice_term = [&](cvc5::Term base, uint32_t hi, uint32_t lo) -> cvc5::Term {
      if (lo > hi || hi >= base.getSort().getBitVectorSize()) {
        return {};
      }
      const Slice_key root{base, hi, lo};
      std::deque<Slice_work> pending{
          {root, {}}
      };
      while (!pending.empty()) {
        auto& work = pending.back();
        if (slice_memo.contains(work.key)) {
          pending.pop_back();
          continue;
        }
        if (work.children.empty()) {
          if (auto value = plan_slice(work); !value.isNull()) {
            slice_memo.emplace(work.key, value);
            pending.pop_back();
          } else {
            for (const auto& child : work.children) {
              if (!slice_memo.contains(child)) {
                pending.push_back({child, {}});
              }
            }
          }
          continue;
        }
        cvc5::Term result;
        if (work.op == cvc5::Kind::NULL_TERM) {
          result = slice_memo.at(work.children.front());
        } else {
          std::vector<cvc5::Term> args;
          if (work.op == cvc5::Kind::ITE) {
            args.push_back(work.key.term[0]);
          }
          for (const auto& child : work.children) {
            args.push_back(slice_memo.at(child));
          }
          result = tm.mkTerm(work.op, args);
        }
        slice_memo.emplace(work.key, result);
        pending.pop_back();
      }
      return slice_memo.at(root);
    };
    auto rewrite_exact_reads = [&](const cvc5::Term& root) {
      std::vector<std::pair<cvc5::Term, bool>> work;
      work.emplace_back(root, false);
      while (!work.empty()) {
        const cvc5::Term t = work.back().first;
        if (exact_rewrite_memo.contains(t)) {
          work.pop_back();
          continue;
        }
        if (auto it = initial_shared_merge.find(t); it != initial_shared_merge.end()) {
          exact_rewrite_memo.emplace(t, it->second);
          work.pop_back();
          continue;
        }
        if (!work.back().second) {
          work.back().second = true;
          for (size_t i = 0; i < t.getNumChildren(); ++i) {
            if (!exact_rewrite_memo.contains(t[i])) {
              work.emplace_back(t[i], false);
            }
          }
          continue;
        }
        work.pop_back();
        if (t.getNumChildren() == 0) {
          exact_rewrite_memo.emplace(t, t);
          continue;
        }
        std::vector<cvc5::Term> children;
        children.reserve(t.getNumChildren());
        bool changed = false;
        for (size_t i = 0; i < t.getNumChildren(); ++i) {
          const auto& child = exact_rewrite_memo.at(t[i]);
          children.push_back(child);
          changed = changed || child != t[i];
        }
        cvc5::Term rebuilt;
        if (!changed) {
          rebuilt = t;
        } else if (t.hasOp()) {
          rebuilt = tm.mkTerm(t.getOp(), children);
        } else {
          rebuilt = tm.mkTerm(t.getKind(), children);
        }

        // Generated Pyrope reconstructs a packed input and then accesses a
        // field as EXTRACT(LSHR(CONCAT(all ports), constant)).  Select the one
        // contributing CONCAT child here; otherwise a one-bit field forces ABC
        // to materialize the entire top-level input bundle.  Only wholly
        // contained constant slices are rewritten.
        if (rebuilt.getKind() == cvc5::Kind::BITVECTOR_EXTRACT && rebuilt.getNumChildren() == 1) {
          const auto op = rebuilt.getOp();
          if (op.getNumIndices() == 2) {
            const uint64_t hi = std::stoull(cvc5::Op(op)[0].toString());
            const uint64_t lo = std::stoull(cvc5::Op(op)[1].toString());
            if (auto sliced = slice_term(rebuilt[0], static_cast<uint32_t>(hi), static_cast<uint32_t>(lo)); !sliced.isNull()) {
              exact_slice_rewrites += sliced != rebuilt ? 1 : 0;
              rebuilt = sliced;
            }
          }
        }
        exact_rewrite_memo.emplace(t, rebuilt);
      }
      return exact_rewrite_memo.at(root);
    };

    // Prepare the direct cuts/address equalities, but run the memory induction
    // first below.  A single hard output cone can consume the whole deadline;
    // prioritizing it would leave no time to prove the array correspondence
    // that unlocks thousands of read merges for those same outputs.
    const size_t n_sub = subs.size();

    // ---- round 1a: memory ports, with unconditional exact-read merges --------
    std::vector<Cone_verdict> sub_v(n_sub, Cone_verdict::Unknown);
    if (n_sub > 0) {
      std::vector<cvc5::Term> sub_terms;
      std::vector<size_t> sub_pending;
      sub_terms.reserve(n_sub);
      sub_pending.reserve(n_sub);
      size_t exact_term_proven = 0;
      size_t simplify_proven = 0;
      for (size_t k = 0; k < n_sub; ++k) {
        const auto& term = subs[k].term;
        // Port obligations are normally DISTINCT(lhs,rhs).  If the two sides
        // become the same hash-consed term after applying unconditional exact
        // read merges, no AIG or SAT call is needed.
        if (!initial_shared_merge.empty() && term.getKind() == cvc5::Kind::DISTINCT && term.getNumChildren() == 2
            && rewrite_exact_reads(term[0]) == rewrite_exact_reads(term[1])) {
          sub_v[k] = Cone_verdict::Proven;
          ++exact_term_proven;
          continue;
        }
        // cvc5's rewriter is particularly valuable for generated Pyrope port
        // accesses: a field may arrive as EXTRACT(LSHR(CONCAT(all inputs), C)),
        // whereas the direct Verilog side has the field symbol itself.  Sending
        // the unreduced CONCAT to ABC makes a 20-bit write cone materialize the
        // entire multi-kilobit top input bundle.  `simplify` is a semantics-
        // preserving term rewrite (it does not use asserted assumptions here).
        const cvc5::Term merged_term = initial_shared_merge.empty() ? term : rewrite_exact_reads(term);
        const cvc5::Term simplified = solver.simplify(merged_term);
        if (simplified == tm.mkFalse()) {
          sub_v[k] = Cone_verdict::Proven;
          ++simplify_proven;
          continue;
        }
        sub_pending.push_back(k);
        sub_terms.push_back(simplified);
      }
      if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr && !initial_shared_merge.empty()) {
        std::fprintf(stderr,
                     "[LEC_CONE] -- exact-read rewrite: %zu packed slice(s), %zu structural + %zu simplified port proof(s), "
                     "%zu pending\n",
                     exact_slice_rewrites, exact_term_proven, simplify_proven, sub_pending.size());
      }
      std::vector<Cone_stats> sub_stats;
      const Cone_merge_map* initial_merge = initial_shared_merge.empty() ? nullptr : &initial_shared_merge;
      const auto pending_v = abc_prove_unsat_batch(sub_terms, opts.conelimit, batch_budget_left(), &sub_stats, initial_merge);
      for (size_t k = 0; k < sub_pending.size(); ++k) {
        sub_v[sub_pending[k]] = pending_v[k];
      }
    }

    // ---- round 1b: direct cuts with discharged shared-current reads ----------
    // Address and memory-port obligations already ran first.  Make every read
    // correspondence unlocked by those memory proofs available to the FIRST
    // direct-output solve.  Trying a multi-kilobit output with forwarding douts
    // still independent can consume the entire deadline before the historical
    // merge-assisted retry gets a turn (RenameBuffer's 10,400-bit commit bus is
    // the canonical example).
    absl::flat_hash_set<std::string> direct_mem_proven = mem_equal_terms;
    for (const auto& [parent, ix] : subs_of) {
      bool all = true;
      for (const size_t k : ix) {
        all = all && sub_v[k] == Cone_verdict::Proven;
      }
      if (all) {
        direct_mem_proven.insert(mem_key_of[parent]);
      }
    }
    Cone_merge_map first_direct_merge;
    for (const auto& c : merge_cands) {
      const bool addr_ok = c.obligation == std::numeric_limits<size_t>::max() || addr_v[c.obligation] == Cone_verdict::Proven;
      const bool array_ok = !c.needs_array || direct_mem_proven.contains(c.mem_key);
      if (addr_ok && array_ok) {
        first_direct_merge.emplace(c.from_dout, c.to_dout);
      }
    }

    // All entries in first_direct_merge are now discharged premises.  Apply
    // them as exact DAG substitutions as well as supplying them to ABC.  The
    // latter alone still makes ABC materialize both large producer cones before
    // recognizing their leaves as the same inputs; direct substitution lets
    // hash-consing and cvc5's rewriter erase equal packed-output fields first.
    for (const auto& [from, to] : first_direct_merge) {
      initial_shared_merge.emplace(from, to);
    }
    // The memo caches rewrites AGAINST THE ROUND-1a MERGE MAP; the map just
    // grew (first_direct_merge) and grows further inside install below, so a
    // stale memo would return round-1a results and silently skip the new
    // substitutions — with WHICH ones skipped depending on what round 1a
    // happened to walk. Reset it here (sound either way, but deterministic).
    exact_rewrite_memo.clear();
    size_t exact_read_values = 0;
    auto install_exact_reads = [&](const Encoded& side) {
      // side.mem_rd is an absl hash map: iterate its keys SORTED so the
      // install order (each insert_or_assign feeds later rewrites) — and
      // therefore the exact terms handed to cvc5/ABC — is process-stable.
      std::vector<std::string_view> keys;
      keys.reserve(side.mem_rd.size());
      for (const auto& [key, ports] : side.mem_rd) {
        (void)ports;
        keys.emplace_back(key);
      }
      std::sort(keys.begin(), keys.end());
      for (const auto& key : keys) {
        for (const auto& port : side.mem_rd.at(std::string(key))) {
          if (port.from_shared_cur && !port.value.isNull()) {
            // NOTE: entries installed here are invisible to sub-DAGs the memo
            // already walked this loop (per-insert invalidation would re-walk
            // the shared producer DAG per port — the memo's whole win). That
            // bounded staleness is sound and, with the sorted order above,
            // now deterministic.
            initial_shared_merge.insert_or_assign(port.dout, solver.simplify(rewrite_exact_reads(port.value)));
            ++exact_read_values;
          }
        }
      }
    };
    install_exact_reads(re);
    install_exact_reads(ie);
    exact_rewrite_memo.clear();

    // Preserve the part of array semantics that an ABC cone otherwise loses:
    // two reads of the same (or already-proven-equal next) array return equal
    // data whenever their addresses are equal.  Globally equal addresses were
    // substituted above.  Keep the remaining relation conditional, as
    //   (addr_a != addr_b) || (dout_a == dout_b).
    // These are sound premises, not guessed correspondences.  A candidate is
    // admitted only after its backing arrays are known equal; an incomplete
    // candidate set can only miss a proof, never create a false one.
    std::vector<cvc5::Term> direct_coherence;
    for (const auto& c : merge_cands) {
      if (!c.conditional || c.obligation == std::numeric_limits<size_t>::max() || addr_v[c.obligation] == Cone_verdict::Proven) {
        continue;
      }
      const bool array_ok = !c.needs_array || direct_mem_proven.contains(c.mem_key);
      if (!array_ok) {
        continue;
      }
      const cvc5::Term dout_equal = tm.mkTerm(cvc5::Kind::EQUAL, {rewrite_exact_reads(c.from_dout), rewrite_exact_reads(c.to_dout)});
      const cvc5::Term coherence = solver.simplify(tm.mkTerm(cvc5::Kind::OR, {rewrite_exact_reads(merge_obl[c.obligation]), dout_equal}));
      if (coherence != tm.mkTrue()) {
        direct_coherence.push_back(coherence);
      }
    }
    cvc5::Term coherence_all;
    for (const auto& c : direct_coherence) {
      coherence_all = coherence_all.isNull() ? c : tm.mkTerm(cvc5::Kind::AND, {coherence_all, c});
    }

    // Merge-assisted direct proofs are deliberately kept out of the persistent
    // standalone-cone cache: their digest does not include the address/array
    // obligations which justify the read substitution.
    std::vector<size_t> try_ix;  // unique parent indices into ind_diffs
    std::vector<cvc5::Term> terms;
    absl::flat_hash_map<size_t, std::vector<size_t>> direct_jobs_of;  // parent -> indices into terms
    std::vector<bool> direct_merge_touched(ind_diffs.size(), false);
    {
      Cone_scan scan;
      // A job is a whole cut or eight bits of a wide output. `parts` are its two sides, or the cut alone, to be simplified first.
      struct Direct_job {
        size_t parent;
        size_t part;
        bool sliced;
      };
      std::vector<Direct_job> jobs;
      std::vector<cvc5::Term> parts;
      std::vector<bool> keep;  // a product stays as written
      for (size_t i = 0; i < ind_diffs.size(); ++i) {
        if (!cached[i] && subs_of.find(i) == subs_of.end()) {
          try_ix.push_back(i);
          cvc5::Term direct = ind_diffs[i].second;
          if (!initial_shared_merge.empty()) {
            const auto rewritten = rewrite_exact_reads(direct);
            direct_merge_touched[i] = rewritten != direct;
            direct = rewritten;
          }
          const bool arithmetic_whole = scan(direct).multiplier;
          const bool wide_external = !arithmetic_whole && !ind_diffs[i].first.starts_with("nxt:") && direct.getKind() == cvc5::Kind::DISTINCT
                                     && direct.getNumChildren() == 2 && direct[0].getSort().isBitVector() && direct[0].getSort() == direct[1].getSort()
                                     && direct[0].getSort().getBitVectorSize() >= 16;
          if (wide_external) {
            const uint32_t width = direct[0].getSort().getBitVectorSize();
            for (uint32_t lo = 0; lo < width; lo += 8) {
              const uint32_t hi = std::min<uint32_t>(width - 1, lo + 7);
              const auto op = tm.mkOp(cvc5::Kind::BITVECTOR_EXTRACT, {hi, lo});
              jobs.push_back({i, parts.size(), true});
              parts.push_back(rewrite_exact_reads(tm.mkTerm(op, {direct[0]})));
              parts.push_back(rewrite_exact_reads(tm.mkTerm(op, {direct[1]})));
            }
          } else {
            jobs.push_back({i, parts.size(), false});
            parts.push_back(direct);
          }
          keep.resize(parts.size(), arithmetic_whole);
        }
      }
      std::vector<cvc5::Term> to_simplify;
      for (size_t part = 0; part < parts.size(); ++part) {
        if (!keep[part]) {
          to_simplify.push_back(parts[part]);
        }
      }
      const auto simplified = solver.simplify_all(to_simplify);
      for (size_t part = 0, next = 0; part < parts.size(); ++part) {
        if (!keep[part]) {
          parts[part] = simplified[next++];
        }
      }
      for (const auto& [parent, part, sliced] : jobs) {
        cvc5::Term job = sliced ? tm.mkTerm(cvc5::Kind::DISTINCT, {parts[part], parts[part + 1]}) : parts[part];
        if (!coherence_all.isNull()) {
          job = tm.mkTerm(cvc5::Kind::AND, {job, coherence_all});
          direct_merge_touched[parent] = true;
        }
        direct_jobs_of[parent].push_back(terms.size());
        terms.push_back(job);
      }
    }
    const size_t n_direct = try_ix.size();
    std::vector<Cone_stats> stats;
    const Cone_merge_map* direct_merge = first_direct_merge.empty() ? nullptr : &first_direct_merge;
    size_t fresh_slice_proven = 0;
    size_t fresh_slice_sat = 0;
    size_t fresh_slice_unknown = 0;
    // Equal operands imply equal results. Prove small differences underneath
    // a common operation before bit-blasting its entire result: two reads of
    // the same packed memory often differ only in their address arithmetic.
    // These are sufficient lemmas, never assumptions. If any lemma does not
    // prove, retain the original output obligation unchanged.
    std::vector<cvc5::Term> congruence_terms;
    std::unordered_map<cvc5::Term, size_t> congruence_index;
    std::vector<std::vector<size_t>> congruence_jobs(terms.size());
    for (size_t job = 0; job < terms.size(); ++job) {
      auto equality = terms[job];
      if (equality.getKind() == cvc5::Kind::AND && equality.getNumChildren() == 2) {
        equality = equality[0];
      }
      if (equality.getKind() != cvc5::Kind::DISTINCT || equality.getNumChildren() != 2) {
        continue;
      }
      std::vector<std::pair<cvc5::Term, cvc5::Term>> work{
          {equality[0], equality[1]}
      };
      std::vector<cvc5::Term> leaves;
      size_t visited = 0;
      while (!work.empty() && leaves.size() <= 64 && ++visited <= 4096) {
        const auto [a, b] = work.back();
        work.pop_back();
        if (a == b) {
          continue;
        }
        bool same_operator = a.getKind() == b.getKind() && a.getNumChildren() == b.getNumChildren() && a.getNumChildren() > 0 && a.hasOp() == b.hasOp();
        if (same_operator && a.hasOp()) {
          same_operator = a.getOp() == b.getOp();
        }
        for (size_t k = 0; same_operator && k < a.getNumChildren(); ++k) {
          same_operator = a[k].getSort() == b[k].getSort() && (a[k] == b[k] || a[k].getSort().isBitVector() || a[k].getSort().isBoolean());
        }
        if (same_operator) {
          for (size_t k = 0; k < a.getNumChildren(); ++k) {
            work.emplace_back(a[k], b[k]);
          }
        } else {
          leaves.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {a, b}));
        }
      }
      if (!work.empty() || leaves.size() > 64 || (leaves.size() == 1 && leaves.front() == equality)) {
        continue;
      }
      if (leaves.empty()) {
        terms[job] = tm.mkFalse();
        continue;
      }
      for (const auto& leaf : leaves) {
        auto [lemma_it, inserted] = congruence_index.emplace(leaf, congruence_terms.size());
        if (inserted) {
          congruence_terms.push_back(leaf);
        }
        congruence_jobs[job].push_back(lemma_it->second);
      }
    }
    size_t congruence_proven = 0;
    if (!congruence_terms.empty()) {
      const auto lemmas = abc_prove_unsat_batch(congruence_terms, opts.conelimit, batch_budget_left());
      for (size_t job = 0; job < terms.size(); ++job) {
        if (!congruence_jobs[job].empty() && std::ranges::all_of(congruence_jobs[job], [&](size_t ix) { return lemmas[ix] == Cone_verdict::Proven; })) {
          terms[job] = tm.mkFalse();
          ++congruence_proven;
        }
      }
    }
    if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr && !congruence_terms.empty()) {
      std::fprintf(stderr, "[LEC_CONE] congruence: %zu/%zu output jobs discharged from %zu operand lemmas\n", congruence_proven, terms.size(),
                   congruence_terms.size());
    }
    // ABC first: it settles bit-level obligations (an adder against its gates)
    // in milliseconds, where a fresh cvc5 slice can spend its 500 ms limit and
    // split again (loop_roll_carry: 15 ms against 2-3 s per definition). The
    // speculative cvc5 slices below then only see what ABC left open (symbolic
    // arrays, cones past ABC's limits).
    std::vector<Cone_verdict> r1 = abc_prove_unsat_batch(terms, opts.conelimit, batch_budget_left(), &stats, direct_merge);
    for (size_t job = 0; job < terms.size(); ++job) {
      if (r1[job] == Cone_verdict::Proven) {
        terms[job] = tm.mkFalse();
      }
    }
    {
      // A few hard slices must not consume the entire pass.
      const auto fresh_deadline = livehd::work_clock::now() + std::chrono::milliseconds(std::max<int64_t>(1, cone_budget_left() / 2));
      bool fresh_budget_spent = false;
      for (const size_t parent : try_ix) {
        if (direct_jobs_of.at(parent).size() <= 1 || fresh_budget_spent) {
          continue;
        }
        const auto& jobs = direct_jobs_of.at(parent);
        constexpr size_t fresh_group_size = 32;
        std::vector<std::pair<size_t, size_t>> ranges;
        for (size_t first = 0; first < jobs.size(); first += fresh_group_size) {
          ranges.emplace_back(first, std::min(jobs.size(), first + fresh_group_size));
        }
        while (!ranges.empty() && !fresh_budget_spent) {
          const auto [first, last] = ranges.back();
          ranges.pop_back();
          cvc5::Term group;
          for (size_t k = first; k < last; ++k) {
            if (terms[jobs[k]] == tm.mkFalse() || r1[jobs[k]] == Cone_verdict::Refuted) {
              continue;  // already settled by congruence or ABC
            }
            group = group.isNull() ? terms[jobs[k]] : tm.mkTerm(cvc5::Kind::OR, {group, terms[jobs[k]]});
          }
          if (group.isNull()) {
            continue;
          }
          cvc5::Solver slice_solver(tm);
          configure_solver(slice_solver, solver_profile(opts.profile), {.has_mem = true, .has_boxes = true, .witness = false});
          slice_solver.setLogic("QF_AUFBV");
          // Use the same bounded read propagation as the parent solver.
          // Fresh output slices can still contain large symbolic arrays.
          slice_solver.setOption("arrays-prop", "1");
          slice_solver.setOption("reproducible-resource-limit", rlimit_of_ticks(500));
          slice_solver.assertFormula(group);
          if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
            std::fprintf(stderr, "[LEC_CONE] fresh slice %s jobs %zu..%zu\n", ind_diffs[parent].first.c_str(), first, last);
          }
          if (acc != nullptr) {
            ++acc->checks;
          }
          const auto check_t0 = livehd::work_clock::now();
          const auto sr = slice_solver.checkSat();
          livehd::work_clock::charge(solver_resource_units(slice_solver));
          solve_spent += livehd::work_clock::now() - check_t0;
          res.solve_work = std::chrono::duration_cast<std::chrono::milliseconds>(solve_spent).count();
          if (sr.isUnsat()) {
            // Keep the existing result/stats plumbing: ABC receives a literal
            // false for an already-discharged job and returns Proven instantly.
            for (size_t k = first; k < last; ++k) {
              terms[jobs[k]] = tm.mkFalse();
            }
            fresh_slice_proven += last - first;
          } else if (last - first > 1) {
            const size_t middle = first + (last - first) / 2;
            ranges.emplace_back(middle, last);
            ranges.emplace_back(first, middle);
          } else if (sr.isSat()) {
            ++fresh_slice_sat;
          } else {
            ++fresh_slice_unknown;
          }
          if (livehd::work_clock::now() >= fresh_deadline || (budget_on && budget_left_ms() <= budget_floor_ms)) {
            fresh_budget_spent = true;
          }
        }
      }
    }
    // A job discharged by congruence or a fresh slice is proven whatever the
    // ABC batch reported for it (it may have expired before reaching it).
    for (size_t job = 0; job < terms.size(); ++job) {
      if (terms[job] == tm.mkFalse()) {
        r1[job] = Cone_verdict::Proven;
      }
    }
    if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
      int addr_ok = 0;
      for (size_t k = 0; k < merge_obl.size(); ++k) {
        addr_ok += addr_v[k] == Cone_verdict::Proven ? 1 : 0;
      }
      // Most merges are now EXACT-address groups that need no solver premise,
      // so `merge_obl` is no longer the merge population: reporting `addr_ok /
      // merge_obl.size()` alone reads as "0/0 read-port merges" on a run with
      // dozens of live merges.
      size_t exact = 0;
      for (const auto& c : merge_cands) {
        exact += c.obligation == std::numeric_limits<size_t>::max() ? 1 : 0;
      }
      std::fprintf(stderr,
                   "[LEC_CONE] -- %zu direct cut(s)/%zu ABC job(s), %zu memory port obligation(s), %zu read-port merge(s) "
                   "(%zu exact-address, %d/%zu address-proved)\n",
                   n_direct, terms.size(), subs.size(), merge_cands.size(), exact, addr_ok, merge_obl.size());
      if (!direct_coherence.empty()) {
        std::fprintf(stderr, "[LEC_CONE] -- %zu conditional read-coherence premise(s)\n", direct_coherence.size());
      }
      if (exact_read_values > 0) {
        std::fprintf(stderr, "[LEC_CONE] -- substituted %zu exact latency-0 read value(s)\n", exact_read_values);
      }
      if (fresh_slice_proven > 0 || fresh_slice_sat > 0 || fresh_slice_unknown > 0) {
        std::fprintf(stderr, "[LEC_CONE] -- fresh slice solver: %zu proven, %zu sat, %zu undecided\n", fresh_slice_proven, fresh_slice_sat,
                     fresh_slice_unknown);
      }
    }
    for (const size_t parent : try_ix) {
      bool all_proven = true;
      bool any_refuted = false;
      bool any_unsupported = false;
      size_t proven_jobs = 0;
      size_t unknown_jobs = 0;
      for (const size_t job : direct_jobs_of.at(parent)) {
        all_proven = all_proven && r1[job] == Cone_verdict::Proven;
        any_refuted = any_refuted || r1[job] == Cone_verdict::Refuted;
        any_unsupported = any_unsupported || r1[job] == Cone_verdict::Unsupported;
        proven_jobs += r1[job] == Cone_verdict::Proven ? 1 : 0;
        unknown_jobs += r1[job] == Cone_verdict::Unknown ? 1 : 0;
        per_cut[parent].pis = std::max(per_cut[parent].pis, stats[job].pis);
        per_cut[parent].ands += stats[job].ands;
        if (per_cut[parent].why.empty() && !stats[job].why.empty()) {
          per_cut[parent].why = stats[job].why;
        }
      }
      verdicts[parent] = all_proven        ? Cone_verdict::Proven
                         : any_refuted     ? Cone_verdict::Refuted
                         : any_unsupported ? Cone_verdict::Unsupported
                                           : Cone_verdict::Unknown;
      if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr && direct_jobs_of.at(parent).size() > 1) {
        std::fprintf(stderr, "[LEC_CONE] -- split %-40s %zu/%zu proven, %zu undecided\n", ind_diffs[parent].first.c_str(), proven_jobs,
                     direct_jobs_of.at(parent).size(), unknown_jobs);
      }
    }
    // A memory cut is discharged exactly when EVERY one of its port obligations
    // is. A port obligation that is definitively SAT means the write logic really
    // differs -- report the parent as a diff (it localizes to that port), rather
    // than a vague "unknown". Only obligations that are NECESSARY for array
    // equality may do that (`can_refute`): a bulk-update obligation is merely
    // sufficient, so a SAT one leaves the parent Unknown for cvc5 to settle.
    absl::flat_hash_set<std::string> mem_proven;  // mem keys whose next-state arrays are proven equal
    absl::flat_hash_set<size_t> entry_proven;     // memory cuts proven entry by entry (below)
    auto aggregate_mem = [&]() {
      mem_proven = mem_equal_terms;  // no cut was built for these: equal by construction
      for (const auto& [parent, ix] : subs_of) {
        bool all = true, any_sat = false;
        for (size_t k : ix) {
          all = all && sub_v[k] == Cone_verdict::Proven;
          any_sat = any_sat || (sub_v[k] == Cone_verdict::Refuted && subs[k].can_refute);
        }
        verdicts[parent] = all ? Cone_verdict::Proven : (any_sat ? Cone_verdict::Refuted : Cone_verdict::Unknown);
        if (all) {
          mem_proven.insert(mem_key_of[parent]);
        }
      }
      for (const size_t parent : entry_proven) {
        verdicts[parent] = Cone_verdict::Proven;
        mem_proven.insert(mem_key_of[parent]);
      }
    };
    aggregate_mem();

    // ---- small memories, entry by entry ---------------------------------------
    // Over a finite index sort two arrays are equal iff they agree at EVERY
    // index, so a memory cut whose per-port obligations differ structurally (a
    // Verilog part-select write against a Pyrope read-modify-write) is the
    // conjunction of one bit-vector obligation per entry. Each read is pushed
    // through the STORE/ITE next-state term (read over write), down to reads of
    // the shared current array, which ABC abstracts to free inputs keyed by the
    // term: the same entry on both sides is the same input. Every index of the
    // sort is enumerated, and an entry obligation only drops premises (or
    // inlines asserted definitions), so its UNSAT is exact; anything else leaves
    // the cut with cvc5. mem_partial_write_lanes: five 4x16 cuts in ~1-2 s of
    // per-entry checks instead of ~8.5 s of array theory.
    {
      constexpr uint32_t max_index_bits = 6;     // 64 entries
      constexpr uint64_t max_entry_bits = 4096;  // entries * width
      std::vector<size_t> e_parent;
      std::vector<cvc5::Term> e_terms;
      for (size_t i = 0; i < ind_diffs.size(); ++i) {
        if (cached[i] || !ind_diffs[i].first.starts_with("mem:") || verdicts[i] == Cone_verdict::Proven || verdicts[i] == Cone_verdict::Refuted) {
          continue;
        }
        const auto& diff = ind_diffs[i].second;
        if (diff.getKind() != cvc5::Kind::DISTINCT || diff.getNumChildren() != 2 || !diff[0].getSort().isArray() || diff[0].getSort() != diff[1].getSort()) {
          continue;
        }
        const auto index_sort = diff[0].getSort().getArrayIndexSort();
        const auto elem_sort = diff[0].getSort().getArrayElementSort();
        if (!index_sort.isBitVector() || !elem_sort.isBitVector() || index_sort.getBitVectorSize() > max_index_bits
            || (uint64_t{1} << index_sort.getBitVectorSize()) * elem_sort.getBitVectorSize() > max_entry_bits) {
          continue;
        }
        const uint32_t w = index_sort.getBitVectorSize();
        std::unordered_map<cvc5::Term, cvc5::Term> memo;
        std::function<cvc5::Term(const cvc5::Term&, const cvc5::Term&)> read = [&](const cvc5::Term& array, const cvc5::Term& index) -> cvc5::Term {
          if (const auto it = memo.find(array); it != memo.end()) {
            return it->second;
          }
          cvc5::Term out;
          if (array.getKind() == cvc5::Kind::STORE) {
            const auto& at = array[1];
            if (at == index) {
              out = array[2];
            } else if (at.isBitVectorValue()) {
              out = read(array[0], index);  // a different constant entry
            } else {
              out = tm.mkTerm(cvc5::Kind::ITE, {tm.mkTerm(cvc5::Kind::EQUAL, {at, index}), array[2], read(array[0], index)});
            }
          } else if (array.getKind() == cvc5::Kind::ITE) {
            out = tm.mkTerm(cvc5::Kind::ITE, {array[0], read(array[1], index), read(array[2], index)});
          } else {
            out = tm.mkTerm(cvc5::Kind::SELECT, {array, index});
          }
          memo.emplace(array, out);
          return out;
        };
        for (uint64_t entry = 0; entry < (uint64_t{1} << w); ++entry) {
          memo.clear();  // one index per pass: the memo is keyed by array alone
          const auto index = tm.mkBitVector(w, entry);
          e_parent.push_back(i);
          e_terms.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {read(diff[0], index), read(diff[1], index)}));
        }
      }
      if (!e_terms.empty()) {
        // Inline the read-port douts and other scalar definitions, and expand the
        // reads nested in the written values (read-modify-write) the same way.
        auto definitions = re.equalities;
        definitions.insert(definitions.end(), ie.equalities.begin(), ie.equalities.end());
        e_terms = expand_cone_definitions(tm, definitions, e_terms);
        const auto ev = abc_prove_unsat_batch(e_terms, opts.conelimit, batch_budget_left(), nullptr, direct_merge);
        // ABC gives up on some of these read-modify-write entries that cvc5
        // settles in milliseconds as plain bit-vector formulas (no array left
        // but reads of the shared current array). Ask it per entry, briefly;
        // the first entry it does not prove leaves the cut whole.
        const auto entry_deadline = livehd::work_clock::now() + std::chrono::milliseconds(std::max<int64_t>(500, cone_budget_left() / 2));
        absl::flat_hash_map<size_t, bool> all;
        size_t by_cvc5 = 0;
        for (size_t k = 0; k < e_terms.size(); ++k) {
          auto [it, fresh] = all.emplace(e_parent[k], true);
          if (!it->second || ev[k] == Cone_verdict::Proven) {
            continue;
          }
          if (ev[k] == Cone_verdict::Refuted || livehd::work_clock::now() >= entry_deadline) {
            it->second = false;
            continue;
          }
          cvc5::Solver entry_solver(tm);
          entry_solver.setLogic("QF_AUFBV");
          entry_solver.setOption("reproducible-resource-limit", rlimit_of_ticks(1000));
          entry_solver.assertFormula(e_terms[k]);
          if (acc != nullptr) {
            ++acc->checks;
          }
          const auto check_t0 = livehd::work_clock::now();
          const bool unsat = entry_solver.checkSat().isUnsat();
          livehd::work_clock::charge(solver_resource_units(entry_solver));
          solve_spent += livehd::work_clock::now() - check_t0;
          res.solve_work = std::chrono::duration_cast<std::chrono::milliseconds>(solve_spent).count();
          it->second = unsat;
          by_cvc5 += unsat ? 1 : 0;
        }
        for (const auto& [parent, proven] : all) {
          if (proven) {
            entry_proven.insert(parent);
          }
        }
        if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
          std::fprintf(stderr, "[LEC_CONE] -- small memories entry by entry: %zu/%zu cut(s) proven from %zu entry obligation(s) (%zu by cvc5)\n",
                       entry_proven.size(), all.size(), e_terms.size(), by_cvc5);
        }
        aggregate_mem();
      }
    }

    // A memory proof made under exact dout correspondence is sound, but its
    // standalone cone digest does not include the surrounding address/read-port
    // relation.  Keep it out of the persistent cone cache, just like the later
    // merge-assisted retries.
    std::vector<bool> merge_assisted(ind_diffs.size(), false);
    int merged_proven = 0;
    if (!initial_shared_merge.empty()) {
      for (const auto& [parent, ix] : subs_of) {
        if (verdicts[parent] == Cone_verdict::Proven) {
          merge_assisted[parent] = true;
        }
      }
    }
    for (const size_t parent : entry_proven) {
      merge_assisted[parent] = true;  // the entry proofs inlined read definitions and assumed the discharged dout merges
    }
    // Any rewrite counts, also one that only substituted a side's own reads: the
    // cut was then proven for THESE addresses, which its digest does not hold.
    for (size_t k = 0; k < n_direct; ++k) {
      if (verdicts[try_ix[k]] == Cone_verdict::Proven && direct_merge_touched[try_ix[k]]) {
        merge_assisted[try_ix[k]] = true;
        ++merged_proven;
      }
    }

    // ---- round 2: retry the residue with all DISCHARGED dout merges ----------
    // NOT cacheable: a merge-assisted proof is a weaker claim than the cone's
    // digest stands for (it assumes the two douts equal), and the digest does not
    // cover the address cones that justify it — a later run with the same cone but
    // different addresses would falsely hit. Re-proving costs milliseconds.
    auto build_merge = [&]() {
      Cone_merge_map m;
      for (const auto& c : merge_cands) {
        const bool addr_ok = c.obligation == std::numeric_limits<size_t>::max() || addr_v[c.obligation] == Cone_verdict::Proven;
        const bool array_ok = !c.needs_array || mem_proven.contains(c.mem_key);
        if (addr_ok && array_ok) {
          m.emplace(c.from_dout, c.to_dout);
        }
      }
      return m;
    };
    Cone_merge_map merge = build_merge();
    if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr && !merge_cands.empty()) {
      std::fprintf(stderr, "[LEC_CONE] -- enabled %zu/%zu discharged read-port merge(s)\n", merge.size(), merge_cands.size());
    }
    // ---- round 2a: unresolved memory obligations get the wider merge set ------
    // A whole-array register file is routinely written from a function of
    // ITSELF (`ex_mask_rf_q <= f8_mask_rf_wdata_d`, which starts life as a copy
    // of `ex_mask_rf_q`), so its bulk-update bus reads the array's own douts.
    // ABC sees each side's dout as a separate free input, which makes that
    // obligation spuriously SAT in round 1 — the same blindness the merge set
    // exists to fix for the direct cuts. Re-run the residue under it before
    // giving up on the parent array cut.
    if (!merge.empty() && n_sub > 0) {
      std::vector<size_t> s_ix;
      std::vector<cvc5::Term> s_terms;
      for (size_t k = 0; k < n_sub; ++k) {
        if (sub_v[k] != Cone_verdict::Proven) {
          s_ix.push_back(k);
          s_terms.push_back(subs[k].term);
        }
      }
      if (!s_terms.empty()) {
        std::vector<Cone_stats> s_stats;
        const std::vector<Cone_verdict> rs = abc_prove_unsat_batch(s_terms, opts.conelimit, batch_budget_left(), &s_stats, &merge);
        bool moved = false;
        for (size_t k = 0; k < s_ix.size(); ++k) {
          if (rs[k] == Cone_verdict::Proven) {
            sub_v[s_ix[k]] = Cone_verdict::Proven;
            moved = true;
          }
        }
        if (moved) {
          const auto before = mem_proven;
          aggregate_mem();
          // A merge-assisted array proof must not be cached: the digest covers
          // the cut, not the address equalities that justified the merge.
          for (const auto& [parent, ix] : subs_of) {
            if (verdicts[parent] == Cone_verdict::Proven && !before.contains(mem_key_of[parent])) {
              merge_assisted[parent] = true;
            }
          }
          merge = build_merge();  // a newly proven array unlocks its forwarding reads' merges
        }
      }
    }
    if (!merge.empty()) {
      std::vector<size_t> m_ix;
      std::vector<cvc5::Term> m_terms;
      for (size_t i = 0; i < ind_diffs.size(); ++i) {
        if (verdicts[i] != Cone_verdict::Proven && subs_of.find(i) == subs_of.end()) {
          m_ix.push_back(i);
          m_terms.push_back(ind_diffs[i].second);
        }
      }
      if (!m_terms.empty()) {
        std::vector<Cone_stats> m_stats;
        const std::vector<Cone_verdict> r2 = abc_prove_unsat_batch(m_terms, opts.conelimit, batch_budget_left(), &m_stats, &merge);
        for (size_t k = 0; k < m_ix.size(); ++k) {
          if (r2[k] == Cone_verdict::Proven) {
            verdicts[m_ix[k]] = Cone_verdict::Proven;
            per_cut[m_ix[k]] = m_stats[k];
            merge_assisted[m_ix[k]] = true;
            ++merged_proven;
          }
        }
      }
    }

    // ---- box congruence: a boxed leaf's next STATE follows from its inputs ----
    // A collapsed / trusted leaf is modeled as
    //     outputs    = UF_out(state)        next_state = UF_next(inputs, state)
    // with the UF symbols, the state symbol AND the input-concat LAYOUT all
    // SHARED between the two designs (encode.hpp `State_box`). So
    // `nxt:leafstate:<box>` is a pure congruence consequence of the per-port
    // `bbin:<box>:<port>` obligations: equal inputs over one layout give one
    // application, hence one next state.
    //
    // Neither engine gets there on its own. ABC cannot blast an APPLY_UF at all,
    // and cvc5 with several UF boxes is in QF_AUFBV with the eager bit-blaster
    // off, where it answers `unknown` in milliseconds — `vpu_lane`,
    // `minion_dcache_replay_queue` and `intpipe_csr_file` each had EVERY `bbin:`
    // cut proven and were left UNKNOWN by exactly these leafstate cuts.
    //
    // Requires the correspondence to be COMPLETE (`unmatched_*` empty): a port
    // one side connects and the other does not has no `bbin:` cut to prove, and
    // contributes 0 to that side's concat — the one way equal-inputs could be
    // claimed without being checked.
    if (res.unmatched_ref.empty() && res.unmatched_impl.empty()) {
      absl::flat_hash_map<std::string, std::pair<int, int>> bbin_tot_ok;  // box tag -> (obligations, proven)
      for (size_t i = 0; i < ind_diffs.size(); ++i) {
        const std::string& n = ind_diffs[i].first;
        if (!n.starts_with("bbin:")) {
          continue;
        }
        const auto last = n.rfind(':');  // the port name is the final component
        if (last == std::string::npos || last <= 5) {
          continue;
        }
        auto& e = bbin_tot_ok[n.substr(5, last - 5)];
        ++e.first;
        e.second += (verdicts[i] == Cone_verdict::Proven) ? 1 : 0;
      }
      // display_name only strips the OUTER control byte of a next-state key, so
      // the leafstate cut reads "nxt:\x01leafstate:<tag>" (the \x01 is invisible
      // in the log, which is exactly how it hides).
      static constexpr std::string_view kLeaf = "nxt:\x01leafstate:";
      for (size_t i = 0; i < ind_diffs.size(); ++i) {
        // Never overwrite a REFUTED cut. The pass may only SUBTRACT what an
        // engine settled; promoting a definitive counterexample to Proven on a
        // congruence argument would turn a real diff into a PROVEN run.
        if (verdicts[i] == Cone_verdict::Proven || verdicts[i] == Cone_verdict::Refuted || !ind_diffs[i].first.starts_with(kLeaf)) {
          continue;
        }
        auto it = bbin_tot_ok.find(ind_diffs[i].first.substr(kLeaf.size()));
        if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
          const std::string got = it == bbin_tot_ok.end() ? std::string{"no bbin group"}
                                                          : std::to_string(it->second.second) + "/" + std::to_string(it->second.first) + " inputs proven";
          std::fprintf(stderr, "[LEC_CONE] boxcong %-56s %s\n", ind_diffs[i].first.c_str(), got.c_str());
        }
        if (it == bbin_tot_ok.end() || it->second.first == 0 || it->second.first != it->second.second) {
          continue;  // some input not proven equal (or no input obligations at all)
        }
        verdicts[i] = Cone_verdict::Proven;
        // Justified by the SIBLING cuts, not by this cut's own digest — the
        // cache key would not carry that, so it must never be stored.
        merge_assisted[i] = true;
      }
    }

    if (livehd::debug::env<"LHD_LEC_CONE_LOG">() != nullptr) {
      for (size_t k = 0; k < n_sub; ++k) {
        std::fprintf(stderr, "[LEC_CONE] sub %-56s %s\n", subs[k].label.c_str(), std::string{cone_verdict_name(sub_v[k])}.c_str());
      }
      for (size_t i = 0; i < ind_diffs.size(); ++i) {
        std::fprintf(stderr, "[LEC_CONE] %-40s %-12s %s pis=%d ands=%d %s\n", ind_diffs[i].first.c_str(), std::string{cone_verdict_name(verdicts[i])}.c_str(),
                     cached[i] ? "CACHED" : (subs_of.count(i) != 0 ? "ports " : "abc   "), per_cut[i].pis, per_cut[i].ands,
                     digests[i].empty() ? "-" : digests[i].c_str());
      }
    }

    std::vector<std::pair<std::string, cvc5::Term>> keep;
    std::vector<std::string> refuted;
    int unsupported = 0;
    int gave_up = 0;
    keep.reserve(ind_diffs.size());
    for (size_t i = 0; i < ind_diffs.size(); ++i) {
      const Cone_verdict v = verdicts[i];
      if (v == Cone_verdict::Proven) {
        ++cones_proven;
        // Report only what abc proved THIS run, unmerged (a cache hit is already
        // stored; a merge-assisted proof must never be stored — see round 2).
        if (!digests[i].empty() && !cached[i] && !merge_assisted[i]) {
          res.cone_proven.push_back(digests[i]);
        }
        continue;
      }
      if (v == Cone_verdict::Refuted) {
        refuted.push_back(ind_diffs[i].first);
      } else if (v == Cone_verdict::Unsupported) {
        ++unsupported;
      } else {
        ++gave_up;
      }
      keep.push_back(std::move(ind_diffs[i]));
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(livehd::work_clock::now() - t0).count();
    if (cones_proven > 0 || !keep.empty()) {
      // Report abc's work and the cache's separately: "N by abc" must mean abc
      // actually proved N this run, or a warm re-run reads as if it re-did work
      // it skipped.
      cones_note = "; cones: " + std::to_string(cones_proven) + "/" + std::to_string(ind_diffs.size()) + " PROVEN (" + std::to_string(cones_proven - cache_hits)
                   + " by abc in " + std::to_string(ms) + "ms";
      if (cache_hits > 0) {
        cones_note += ", " + std::to_string(cache_hits) + " from cache";
      }
      if (merged_proven > 0) {
        cones_note += ", " + std::to_string(merged_proven) + " via dout merge";
      }
      cones_note += ")";
      if (!keep.empty()) {
        cones_note += " (residue " + std::to_string(keep.size()) + ": " + std::to_string(refuted.size()) + " diff, " + std::to_string(gave_up) + " undecided, "
                      + std::to_string(unsupported) + " unsupported)";
      }
      // A refuted cone localizes a mismatch to ONE register. Report it as a
      // lead, never as a verdict: the induction step assigns current state
      // freely, so the failing assignment may not be reachable -- cvc5 (with
      // the witness path) still decides.
      if (lec_cones_report(opts.cones) && !refuted.empty()) {
        cones_note += "; cone diffs {" + join_capped(refuted) + "}";
      }
    }
    // `keep` took every unproven cut by move: always put it back, or later
    // readers (the witness `diff` names, the state-cut test) see moved-from
    // empty names even when nothing was proven.
    ind_diffs = std::move(keep);
    if (cones_proven > 0) {
      bad = cvc5::Term();
      for (const auto& [dn, dt] : ind_diffs) {
        bad = bad.isNull() ? dt : tm.mkTerm(cvc5::Kind::OR, {bad, dt});
      }
    }
  }
  if (!cones_note.empty()) {
    res.detail += cones_note;
  }

  const bool incomplete = !res.unmatched_ref.empty() || !res.unmatched_impl.empty();
  const bool dead_state_only = one_sided_unobservable(res.unmatched_ref, res.unmatched_impl);
  const bool blocking_incomplete = incomplete && !dead_state_only;
  if (!res.unmatched_ref.empty()) {
    res.detail += "; " + std::to_string(res.unmatched_ref.size()) + " ref-only cut point(s) {" + join_capped(res.unmatched_ref) + "}";
  }
  if (!res.unmatched_impl.empty()) {
    res.detail += "; " + std::to_string(res.unmatched_impl.size()) + " impl-only cut point(s) {" + join_capped(res.unmatched_impl) + "}";
    res.detail += bbin_models_hint(res.unmatched_impl);
  }

  if (opts.assumptions != nullptr || opts.design_assumes) {
    cvc5::Result ar = solve_check();
    if (!ar.isSat()) {
      res.verdict = Verdict::Undecided;
      res.detail += ar.isUnsat() ? "; active assumption set is CONTRADICTORY (every comparison holds vacuously)"
                                 : "; active assumption consistency check undecided" + cvc5_undecided_detail(ar, opts.work_budget);
      return res;
    }
  }

  if (bad.isNull()) {
    // Nothing left to compare. Two very different reasons land here:
    //   * the cone pass already discharged every obligation (cones_proven > 0) --
    //     a REAL proof, every compare point was checked and held; or
    //   * there was no common cut point at all -- the miter is EMPTY, so this run
    //     established nothing. That is not equivalence, and reporting it as
    //     Proven made `lhd lec` on an empty module print "PROVEN equivalent" and
    //     exit 0 with no warning. Flag it so the driver hard-fails instead.
    if (!blocking_incomplete && cones_proven > 0) {
      res.verdict = Verdict::Proven;
      res.detail += "; every cut discharged by the cone pass";
      if (dead_state_only) {
        res.detail += "; one-sided internal state is unobservable from every common obligation";
      }
      gate_packed_scalar_step();
      return res;
    }
    res.nothing_compared = true;
    res.verdict = Verdict::Undecided;
    res.detail
        += incomplete ? "; no COMMON outputs to compare (correspondence incomplete)" : "; nothing to compare: neither side exposes an output or state cell";
    return res;
  }

  // Witness = diverging COMMON outputs + the satisfying assignment. Built on every
  // SAT (useful for iteration even when the verdict is gated to Unknown by an
  // incomplete correspondence). Collect-then-sort: `re.outputs`/`shared` are
  // flat_hash_maps with run-varying order, which would make the text irreproducible.
  auto build_witness = [&]() -> std::string {
    if (!opts.witness) {
      return {};
    }
    std::vector<std::string> diff_toks;
    for (const auto& [name, rv] : re.outputs) {
      auto it = ie.outputs.find(name);
      if (it == ie.outputs.end()) {
        continue;
      }
      int w = std::max(rv.width, it->second.width);
      cvc5::Term rval = solver.getValue(fit_to(tm, rv, w));
      cvc5::Term ival = solver.getValue(fit_to(tm, it->second, w));
      if (!rval.isNull() && !ival.isNull() && rval.getBitVectorValue(10) != ival.getBitVectorValue(10)) {
        diff_toks.push_back(display_name(name) + "(ref=" + rval.getBitVectorValue(10) + " impl=" + ival.getBitVectorValue(10) + ")");
      }
    }
    std::sort(diff_toks.begin(), diff_toks.end());
    std::string diffs;
    for (const auto& t : diff_toks) {
      if (!diffs.empty()) {
        diffs += ", ";
      }
      diffs += t;
    }
    // Inputs and STATE apart (suggestions6 1.6): the step starts from an
    // arbitrary state, and that state is what a reader needs to judge whether
    // the CEX is reachable. A paired state key is ONE shared symbol (the
    // hypothesis says both sides hold it); a one-sided state is named per side.
    auto is_state = [&](const std::string& name) { return ind_side[0].contains(name) || ind_side[1].contains(name); };
    std::vector<std::string> toks;
    std::vector<std::string> state_toks;
    for (const auto& [name, v] : shared) {
      cvc5::Term val = solver.getValue(v.term);
      if (val.isNull()) {
        continue;
      }
      (is_state(name) ? state_toks : toks).push_back(display_name(name) + "=" + val.getBitVectorValue(10));
    }
    const Encoded* side_enc[2] = {&re, &ie};
    for (int sx = 0; sx < 2; ++sx) {
      for (const auto& [name, v] : side_enc[sx]->inputs) {
        if (shared.contains(name) || !ind_side[sx].contains(name) || v.term.isNull()) {
          continue;
        }
        cvc5::Term val = solver.getValue(v.term);
        if (!val.isNull()) {
          state_toks.push_back(std::string(sx == 0 ? "ref." : "impl.") + display_name(name) + "=" + val.getBitVectorValue(10));
        }
      }
    }
    auto join_sorted = [](std::vector<std::string>& v) {
      std::sort(v.begin(), v.end());
      std::string out;
      for (const auto& t : v) {
        if (!out.empty()) {
          out += ", ";
        }
        out += t;
      }
      return out;
    };
    std::string w = join_sorted(toks);
    if (!state_toks.empty()) {
      w += (w.empty() ? "" : " ") + std::string("| state: ") + join_sorted(state_toks);
    }
    std::vector<std::string> free_toks;
    for (const auto& t : ie.free_undef) {
      if (cvc5::Term val = solver.getValue(t); !val.isNull()) {
        free_toks.push_back(t.getSymbol() + "=" + val.getBitVectorValue(10));
      }
    }
    if (!free_toks.empty()) {
      w += (w.empty() ? "" : " ") + std::string(kFree_undef_label) + join_sorted(free_toks);
    }
    return (diffs.empty() ? "" : "diff " + diffs + " @ ") + w;
  };

  // ── Input-space case-split cube sweep (formal.partitions / formal.split) ─────────
  // run_case_split forks N workers and hands each a disjoint slice of the control
  // input's values via opts._split_values. Here (inside one worker) we prove `bad`
  // UNSAT under sel==v for every assigned v: substituting the constant folds every
  // control-dependent wide operator (a variable barrel shift becomes a static
  // slice), so each cube is a trivial query. Combinational only (run_case_split
  // gates on it), so no unreachable-state concern — a SAT cube is a genuine CEX.
  if (!opts._split_values.empty()) {
    if (auto sit = shared.find(opts._split_name); sit != shared.end()) {
      cvc5::Term sel = sit->second.term;
      uint32_t sel_w = static_cast<uint32_t>(sit->second.width);
      int proven = 0, undecided = 0, by_cones = 0;
      std::string cube_why;  // the first undecided cube's own cvc5 reason
      // A product is no trivial query in any cube: ask the cone engines before cvc5, until a cube they do not settle.
      bool ask_cones = lec_cones_try(opts.cones) && has_multiply(bad);
      for (uint64_t v : opts._split_values) {
        cvc5::Term vc = tm.mkBitVector(sel_w, v);  // mkBitVector takes v mod 2^sel_w
        if (ask_cones) {
          std::vector<cvc5::Term> cones;
          for (const auto& [name, diff] : ind_diffs) {
            cones.push_back(diff.substitute(sel, vc));
          }
          const auto settled = abc_prove_unsat_batch(cones, opts.conelimit, batch_budget_left());
          ask_cones = std::ranges::all_of(settled, [](Cone_verdict c) { return c == Cone_verdict::Proven; });
          if (ask_cones) {
            ++proven;
            ++by_cones;
            continue;
          }
        }
        solver.push();
        solver.assertFormula(bad.substitute(sel, vc));                  // folded miter
        solver.assertFormula(tm.mkTerm(cvc5::Kind::EQUAL, {sel, vc}));  // pin sel so the witness reads it
        cvc5::Result cr = solve_check();
        if (cr.isSat()) {
          res.witness = build_witness();
          solver.pop();
          res.detail += "; case-split " + opts._split_name + "=" + std::to_string(v) + " DIFFERS";
          res.verdict = incomplete ? Verdict::Undecided : Verdict::Refuted;
          return res;
        }
        if (cr.isUnsat()) {
          ++proven;
        } else {
          if (cube_why.empty()) {
            cube_why = "; first undecided cube " + opts._split_name + "=" + std::to_string(v) + cvc5_undecided_detail(cr, opts.work_budget);
          }
          ++undecided;
        }
        solver.pop();
      }
      res.detail += "; case-split " + opts._split_name + "[" + std::to_string(sel_w) + "b] " + std::to_string(proven) + "/"
                    + std::to_string(opts._split_values.size()) + " cubes UNSAT"
                    + (by_cones ? " (" + std::to_string(by_cones) + " by the cone engines)" : std::string{})
                    + (undecided ? (", " + std::to_string(undecided) + " undecided" + cube_why) : std::string{});
      if (undecided > 0) {
        res.verdict = Verdict::Undecided;
        return res;
      }
      res.verdict = blocking_incomplete ? Verdict::Undecided : Verdict::Proven;
      if (res.verdict == Verdict::Proven && dead_state_only) {
        res.detail += "; one-sided internal state is unobservable from every common obligation";
      }
      gate_packed_scalar_step();
      return res;
    }
    // sel symbol absent (should not happen): fall through to the monolithic solve.
  }

  // Combinational / inductive miter: UNSAT iff the designs agree on every COMMON
  // output for all inputs (and assumed-equal current state). The monolithic OR of
  // ~100 next-state + output diffs is a single huge query that cvc5's eager
  // bitblast chokes on (UNKNOWN) for a complex dual-issue pipeline. Proving each
  // cut's diff UNSAT independently is the SAME proof (OR UNSAT iff every disjunct
  // is) but each query is a small, focused combinational cone, so the easy cuts
  // discharge instantly and only the genuinely-hard ones (the branch/forwarding
  // cone) are ever the bottleneck. Opt-in via LHD_LEC_DECOMP; any SAT/unknown falls
  // through to the monolithic solve so the witness path is unchanged.
  if ((lec_decompose_try(opts.decompose) || livehd::debug::env<"LHD_LEC_DECOMP">() != nullptr) && !ind_diffs.empty()) {
    int proven = 0;
    bool any_sat = false;
    std::vector<std::string> hard;
    std::string hard_why;  // the first undecided cut's own cvc5 reason
    for (const auto& [dn, dt] : ind_diffs) {
      const auto cut_t0 = livehd::work_clock::now();
      solver.push();
      solver.assertFormula(dt);
      cvc5::Result dr = solve_check();
      if (dr.isSat() && livehd::debug::env<"LHD_LEC_DECOMP_LOG">() != nullptr) {
        // The two compared values of a differing cut (a valid-qualified cut
        // wraps its DISTINCT in an AND with the guard).
        cvc5::Term d = dt;
        if (d.getKind() == cvc5::Kind::AND && d.getNumChildren() == 2) {
          d = d[1];
        }
        if (d.getKind() == cvc5::Kind::DISTINCT && d.getNumChildren() == 2) {
          std::fprintf(stderr, "[LEC_CUT] %s ref=%s\n[LEC_CUT] %s imp=%s\n", dn.c_str(), solver.getValue(d[0]).toString().c_str(), dn.c_str(),
                       solver.getValue(d[1]).toString().c_str());
        }
      }
      solver.pop();
      const auto cut_ms = std::chrono::duration_cast<std::chrono::milliseconds>(livehd::work_clock::now() - cut_t0).count();
      if (dr.isUnsat()) {
        ++proven;
      } else {
        hard.push_back(dn);  // SAT (real diff) or undecided (cvc5 too weak for this cone)
        if (dr.isSat()) {
          any_sat = true;
        } else if (hard_why.empty()) {
          hard_why = "; first undecided cut " + dn + cvc5_undecided_detail(dr, opts.work_budget);
        }
      }
      if (livehd::debug::env<"LHD_LEC_DECOMP_LOG">() != nullptr) {
        std::fprintf(stderr, "[LEC_CUT] %-44s %-8s %lldms\n", dn.c_str(), dr.isUnsat() ? "PROVEN" : (dr.isSat() ? "DIFF" : "undecided"),
                     static_cast<long long>(cut_ms));
      }
    }
    if (hard.empty() && !blocking_incomplete) {
      res.verdict = Verdict::Proven;
      res.detail += "; decomposed (" + std::to_string(proven) + " cuts each UNSAT)";
      if (dead_state_only) {
        res.detail += "; one-sided internal state is unobservable from every common obligation";
      }
      gate_packed_scalar_step();
      return res;
    }
    res.detail += "; decomposed: " + std::to_string(proven) + "/" + std::to_string(ind_diffs.size()) + " cuts PROVEN"
                  + (hard.empty() ? std::string{} : ", " + std::to_string(hard.size()) + " unresolved {" + join_capped(hard) + "}");
    if (!lec_decompose_fallback(opts.decompose)) {
      // decompose=true (diagnostic): report the per-cut residue, do NOT run the
      // monolithic solve. (proven==0 && complete learned nothing -> fall through.)
      if (proven > 0 || incomplete) {
        res.verdict = Verdict::Undecided;
        res.detail += hard_why + " (monolithic skipped: formal.lec.decompose=true, escalation disabled)";
        return res;
      }
    } else if (!any_sat && !hard.empty()) {
      // auto, but every residual cut was undecided (cvc5 too weak): the larger
      // monolithic OR is only harder, so skip it and report the cuts' own cause.
      res.verdict = Verdict::Undecided;
      res.detail += "; monolithic skipped (residual cuts undecided, larger miter no easier)" + hard_why;
      return res;
    }
    // auto with a SAT cut, or all cuts proven but the correspondence is incomplete
    // (a cheap monolithic UNSAT yields the right "matched portion" verdict): fall
    // through to the monolithic solve for the definitive verdict + witness.
  }
  solver.assertFormula(bad);
  cvc5::Result r = solve_check();

  if (r.isUnsat()) {
    // COMMON outputs agree. Proven only if the correspondence is also complete.
    if (blocking_incomplete) {
      res.verdict = Verdict::Undecided;
      res.detail += "; matched portion EQUIVALENT (only the unmatched cut points above remain)";
    } else {
      res.verdict = Verdict::Proven;
      if (dead_state_only) {
        res.detail += "; one-sided internal state is unobservable from every common obligation";
      }
    }
  } else if (r.isSat()) {
    res.witness = build_witness();
    // Does this miter cut any STATE? A `\x01`-prefixed compare point is a
    // next-state/memory cut; only outputs otherwise. With no state cut there is
    // no arbitrary start state to be unreachable.
    const bool has_state_cut = ind_has_state_cut;
    // A divergence on a COMMON output is a genuine refutation when the
    // correspondence is complete. With unmatched cut points the engine cannot
    // attribute the divergence soundly (a matched ref output may read a ref-only
    // flop), so it reports Unknown but still surfaces the witness for iteration.
    if (incomplete) {
      res.verdict = Verdict::Undecided;
      res.detail += "; matched portion DIFFERS (witness below; may be an artifact of the unmatched cut points)";
      // One-sided STATE (a next-state or memory cut point) is what the
      // inductive step cannot pair: name it, so a pinned engine=ind reads
      // REFUTED-unchecked (undecided_outcome) and engine=auto defers to the
      // bmc leg's cause (deciding_attempt). One-sided BOX points (bbin:/bbox:)
      // stay an internal UNPAIRED trigger for the hierarchical driver.
      auto names_state = [](const std::vector<std::string>& v) {
        return std::any_of(v.begin(), v.end(), [](const std::string& n) { return n.starts_with("nxt:") || n.starts_with("mem:"); });
      };
      if (names_state(res.unmatched_ref) || names_state(res.unmatched_impl)) {
        res.detail += "; the inductive engine cannot check this functionality without a complete state correspondence "
                      "(bmc from reset can)";
      }
    } else if (has_state_cut) {
      // ONLY A SURE COUNTEREXAMPLE IS A FAILURE.
      //
      // The inductive step starts from an ARBITRARY equal state, so a
      // single-step CEX may sit on a state the design can never reach -- and
      // then the two designs ARE equivalent and this is a FALSE refutation.
      // Measured: a mod-10 counter spelled `s == 9` vs `s >= 9` agrees on every
      // reachable state 0..9, and 1-induction "refutes" it from s=62.
      //
      // So an inductive-only CEX is UNKNOWN -- a lead to investigate, never the
      // exit-10 "here is a counterexample". `auto` already applied this rule via
      // its bmc leg; `--set formal.engine=ind` bypassed it and reported exit 10
      // on equivalent designs.
      //
      // A STATELESS miter has no unreachable start state, so its CEX is real and
      // still refutes -- that is what `has_state_cut` distinguishes.
      res.verdict = Verdict::Undecided;
      res.detail  += "; single-step CEX from an ARBITRARY start state -- may be UNREACHABLE, so NOT a disproof: the "
                     "inductive engine cannot check this functionality (the witness is a lead; bmc starts from reset "
                     "and can confirm it)";
    } else {
      res.verdict = Verdict::Refuted;
    }
  } else {
    res.verdict = Verdict::Undecided;
    res.detail += "; checkSat undecided" + cvc5_undecided_detail(r, opts.work_budget);
  }
  gate_packed_scalar_step();
  return res;
}

namespace {

// True when any node matching `pred` exists in the SAME universe
// copy_loop_scratch() copies: the design's own definition closure plus the
// `sub_lib` externals. The gate must never be narrower than the thing it gates
// -- a `--lib` body lives in ANOTHER library, so neither root's closure nor its
// library-level has_loop_subnodes() flag can see it, and a compact loop missed
// here is never materialized: the query then compares count-1 replicas that are
// not there (a false PROVEN).
//
// Only CROSS-library sub_lib entries need that extra scan, though. Not every
// caller passes a `--lib` external set: pass.formal fills sub_lib with EVERY
// graph of the compile unit, so scanning same-library members would let one
// loop anywhere in the design route every loop-free root through the scratch
// copy+materialize path (and one copy failure there returns unsupported, which
// pass.formal reads as a correlation mismatch and silently discharges NO
// hierarchy contract). A same-library graph instantiated under root is already
// in scan(root)'s definition closure; one that is not instantiated under root
// cannot change this comparison either way.
template <class Pred>
bool any_loop_subnode(hhds::Graph* root, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib, Pred pred) {
  const auto scan = [&pred](hhds::Graph* def_root) {
    if (def_root == nullptr) {
      return false;
    }
    if (const auto io = def_root->get_io(); io && io->get_library() != nullptr && !io->get_library()->has_loop_subnodes()) {
      return false;
    }
    for (const auto& graph : def_root->definitions().graphs()) {
      for (const auto node : graph->body().nodes()) {
        if (pred(node)) {
          return true;
        }
      }
    }
    return false;
  };

  if (scan(root)) {
    return true;
  }
  if (sub_lib != nullptr) {
    // get_io() hands back a TEMPORARY shared_ptr (weak_ptr::lock) that can be
    // empty, so bind it before dereferencing.
    hhds::GraphLibrary* root_lib = nullptr;
    if (root != nullptr) {
      if (const auto root_io = root->get_io(); root_io) {
        root_lib = root_io->get_library();
      }
    }
    for (const auto& [gid, external] : *sub_lib) {
      if (root_lib != nullptr && external != nullptr) {
        if (const auto external_io = external->get_io(); external_io && external_io->get_library() == root_lib) {
          continue;  // same library => already covered by scan(root)'s closure
        }
      }
      if (scan(external)) {
        return true;
      }
    }
  }
  return false;
}

bool has_native_loops(hhds::Graph* root, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  return any_loop_subnode(root, sub_lib, [](const auto& node) { return node.is_loop_subnode(); });
}

bool has_activation_loops(hhds::Graph* root, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  return any_loop_subnode(root, sub_lib, [](const auto& node) {
    const auto loop = node.subnode_loop();
    return loop && loop->activation_input;
  });
}

bool copy_loop_scratch(hhds::Graph* source, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib, hhds::GraphLibrary& scratch,
                       std::shared_ptr<hhds::Graph>& scratch_top, std::vector<std::shared_ptr<hhds::Graph>>& scratch_graphs) {
  if (source == nullptr) {
    return false;
  }
  const auto source_io = source->get_io();
  auto* source_lib = source_io ? source_io->get_library() : nullptr;
  if (source_lib == nullptr) {
    return false;
  }

  // copy_from is definition-local, so copy the closure callee-first. The
  // scratch library owns every body and occurrence materialization can never
  // mutate the shared source design.
  for (const auto& graph : source->definitions().graphs()) {
    if (!scratch.copy_from(*source_lib, graph->get_name())) {
      return false;
    }
  }
  if (sub_lib != nullptr) {
    for (const auto& [gid, external] : *sub_lib) {
      if (external == nullptr || scratch.find_io(external->get_name())) {
        continue;
      }
      const auto external_io = external->get_io();
      auto* external_lib = external_io ? external_io->get_library() : nullptr;
      if (external_lib == nullptr) {
        return false;
      }
      for (const auto& graph : external->definitions().graphs()) {
        if (!scratch.find_io(graph->get_name()) && !scratch.copy_from(*external_lib, graph->get_name())) {
          return false;
        }
      }
    }
  }

  for (const auto gid : scratch.all_gids()) {
    if (auto graph = scratch.get_graph(gid)) {
      scratch_graphs.push_back(std::move(graph));
    }
  }
  auto top_io = scratch.find_io(source->get_name());
  scratch_top = top_io ? top_io->get_graph() : std::shared_ptr<hhds::Graph>{};
  return scratch_top != nullptr;
}

// A Sub port reinterprets a driver that does not fit it (graph/inline_sub.hpp,
// Sub port boundary). The occurrence view threads a sink straight to its leaf
// driver, so it does not see that step: a width-less carry-in fed by the
// previous ordinal's 32-bit carry-out was proved at 32 bits, a false PROVEN
// against the netlist's own Verilog, which keeps one bit -- through a rolled
// loop and through the same loop once materialized into ordinary Subs. The fit
// spells each boundary as the Get_mask/Sext the connection performs, the steps
// cgen spells: a callee output at its port (per definition, before its output
// pin), then at the parent net the instance output drives (per instance, at
// its readers), and a Sub input at its port (per instance, in the parent).
struct Port_fit {
  hhds::Graph* graph;
  hhds::Pin_class driver;
  hhds::Pin_class sink;
  int bits;
  bool is_signed;
};

// The net steps go first: when an instance output feeds another instance's
// input or its parent's own output pin, that port step then reads the fitted
// net, so the two chain instead of both rewiring the same edge.
enum class Fit_step { net, port };

template <typename Graphs>
std::vector<Port_fit> unfit_sub_ports(const Graphs& graphs, const hhds::Graph* root, Fit_step step, bool first_only) {
  std::vector<Port_fit> todo;
  const auto note = [&](hhds::Graph* graph, const hhds::Pin_class& sink, int bits, bool is_signed) {
    for (const auto& driver : sink.get_driver_pins()) {
      if (!gu::driver_fits_port(driver, bits, is_signed)) {
        todo.push_back(Port_fit{graph, driver, sink, bits, is_signed});
      }
    }
    return first_only && !todo.empty();
  };
  for (const auto& graph : graphs) {
    if (graph == nullptr) {
      continue;
    }
    if (step == Fit_step::port && graph.get() != root) {
      if (const auto io = graph->get_io()) {
        for (const auto& decl : io->get_output_pin_decls()) {
          const auto out = graph->get_output_pin(decl.name);
          if (!out.is_invalid() && note(graph.get(), out, gu::sub_port_width(out, *io, decl.name), !decl.unsign)) {
            return todo;
          }
        }
      }
    }
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) != Ntype_op::Sub || node.is_loop_subnode()) {
        continue;
      }
      const auto io = node.get_subnode_io();
      const auto callee = node.get_subnode_graph();
      if (io == nullptr || callee == nullptr) {
        continue;  // a blackbox: the encoder already truncates to its declared ports
      }
      if (step == Fit_step::port) {
        for (const auto& decl : io->get_input_pin_decls()) {
          const auto sink = node.try_get_sink_pin(decl.port_id);
          if (!sink.is_invalid() && note(graph.get(), sink, gu::sub_port_width(callee->get_input_pin(decl.name), *io, decl.name), !decl.unsign)) {
            return todo;
          }
        }
        continue;
      }
      // The net step: the callee's port step bounds the value to the port's
      // range, so the net reinterprets it only when that range does not fit
      // the instance pin's own stamp (0 = unstamped, nothing to say).
      for (const auto& decl : io->get_output_pin_decls()) {
        const auto drv = node.try_get_driver_pin(decl.port_id);
        const int net_bits = drv.is_invalid() ? 0 : gu::bits_of(drv);
        if (net_bits == 0) {
          continue;
        }
        const bool net_sign = !gu::is_unsign(drv);
        const int port_bits = gu::sub_port_width(callee->get_output_pin(decl.name), *io, decl.name);
        if (gu::range_fits_port(port_bits, !decl.unsign, net_bits, net_sign)) {
          continue;
        }
        for (const auto& e : drv.out_edges()) {
          todo.push_back(Port_fit{graph.get(), drv, e.sink, net_bits, net_sign});
        }
        if (first_only && !todo.empty()) {
          return todo;
        }
      }
    }
  }
  return todo;
}

// Scratch graphs only (the fit rewires every unfit boundary in place).
void fit_sub_port_widths(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, const hhds::Graph* root) {
  const bool dump = livehd::debug::env<"LHD_LEC_DUMP_FIT">() != nullptr;
  for (const auto step : {Fit_step::net, Fit_step::port}) {
    // One fit per (graph, driver, width, sign): an instance output read by
    // several sinks is spelled once and fanned out, as cgen declares the net
    // once. The graph is part of the key because Pin_class equality is
    // pid-only (graph-local), and the step walks every definition.
    absl::flat_hash_map<std::tuple<const hhds::Graph*, hhds::Pin_class, int, bool>, hhds::Pin_class> fitted_of;
    for (const auto& b : unfit_sub_ports(graphs, root, step, false)) {
      if (dump) {
        std::fprintf(stderr, "[LEC_FIT] %s: %s -> %s fit to %s %d bit(s)\n", std::string{b.graph->get_name()}.c_str(), gu::wire_name(b.driver).c_str(),
                     gu::wire_name(b.sink).c_str(), b.is_signed ? "signed" : "unsigned", b.bits);
      }
      auto [it, fresh] = fitted_of.try_emplace(std::tuple<const hhds::Graph*, hhds::Pin_class, int, bool>{b.graph, b.driver, b.bits, b.is_signed});
      if (fresh) {
        it->second = gu::fit_to_port(*b.graph, b.driver, b.bits, b.is_signed);
      }
      b.sink.del_sink(b.driver);
      it->second.connect_sink(b.sink);
    }
  }
}

bool has_unfit_sub_port(hhds::Graph* root) {
  if (root == nullptr) {
    return false;
  }
  const auto& graphs = root->definitions().graphs();
  return !unfit_sub_ports(graphs, root, Fit_step::net, true).empty() || !unfit_sub_ports(graphs, root, Fit_step::port, true).empty();
}

bool build_activation_scratch(hhds::Graph* source, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib, hhds::GraphLibrary& scratch,
                              std::shared_ptr<hhds::Graph>& scratch_top, std::vector<std::shared_ptr<hhds::Graph>>& scratch_graphs) {
  if (!copy_loop_scratch(source, sub_lib, scratch, scratch_top, scratch_graphs) || !graph_util::materialize_occurrences_all(scratch_graphs, "pass.lec")) {
    return false;
  }
  fit_sub_port_widths(scratch_graphs, scratch_top.get());
  return true;
}

std::string def_entity(std::string_view name) {
  const auto dot = name.rfind('.');
  return std::string(dot == std::string_view::npos ? name : name.substr(dot + 1));
}

bool collapse_names_def(hhds::Graph* root, std::string_view full_name, const Lec_options& opts) {
  if (root == nullptr) {
    return false;
  }
  const std::string entity = def_entity(full_name);
  int entity_count = 0;
  for (const auto& graph : root->definitions().graphs()) {
    if (def_entity(graph->get_name()) == entity) {
      ++entity_count;
    }
  }
  for (const auto& name : opts.collapse) {
    if (name == full_name || (entity_count == 1 && name == entity)) {
      return true;
    }
  }
  return false;
}

// Only unresolved hierarchy belongs to the current obligation. A discharged
// child is a sequence box; expanding loops inside its implementation repeats a
// proof already completed below us (and can exceed the expansion limit).
std::vector<std::shared_ptr<hhds::Graph>> unresolved_loop_graphs(const std::shared_ptr<hhds::Graph>& root, const Lec_options& opts) {
  std::vector<std::shared_ptr<hhds::Graph>> graphs;
  absl::flat_hash_set<hhds::Gid> seen;
  std::vector<std::shared_ptr<hhds::Graph>> work{root};
  while (!work.empty()) {
    auto graph = std::move(work.back());
    work.pop_back();
    if (!graph || !seen.insert(graph->get_gid()).second) {
      continue;
    }
    graphs.push_back(graph);
    for (auto node : graph->body().nodes()) {
      if (graph_util::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      auto io = node.get_subnode_io();
      if (io && !collapse_names_def(root.get(), io->get_name(), opts)) {
        work.push_back(node.get_subnode_graph());
      }
    }
  }
  return graphs;
}

struct Loop_port_contract {
  std::string name;
  uint32_t bits = 0;
  bool unsign = false;
  bool operator==(const Loop_port_contract&) const = default;
};

struct Loop_contract {
  int64_t first = 0;
  int64_t step = 0;
  uint64_t count = 0;
  std::optional<Loop_port_contract> index;
  std::optional<Loop_port_contract> activation;
  std::optional<Loop_port_contract> next_active;
  std::vector<Loop_port_contract> inputs;
  std::vector<Loop_port_contract> outputs;
  std::vector<std::pair<Loop_port_contract, Loop_port_contract>> carries;
  bool valid = false;
  bool operator==(const Loop_contract&) const = default;
};

std::optional<Loop_port_contract> loop_port(const hhds::GraphIO& io, hhds::Port_id pid, bool input) {
  const auto& decls = input ? io.get_input_pin_decls() : io.get_output_pin_decls();
  for (const auto& decl : decls) {
    if (decl.port_id == pid) {
      return Loop_port_contract{std::string(decl.name), static_cast<uint32_t>(decl.bits), decl.unsign};
    }
  }
  return std::nullopt;
}

Loop_contract loop_contract(const hhds::Node_class& node) {
  Loop_contract out;
  const auto loop = node.subnode_loop();
  const auto io = node.get_subnode_io();
  if (!loop || !io) {
    return out;
  }
  try {
    node.subnode_group().validate();
  } catch (const std::exception&) {
    return out;
  }
  out.first = loop->first;
  out.step = loop->step;
  out.count = loop->count;
  for (const auto& decl : io->get_input_pin_decls()) {
    out.inputs.push_back(Loop_port_contract{std::string(decl.name), static_cast<uint32_t>(decl.bits), decl.unsign});
  }
  for (const auto& decl : io->get_output_pin_decls()) {
    out.outputs.push_back(Loop_port_contract{std::string(decl.name), static_cast<uint32_t>(decl.bits), decl.unsign});
  }
  auto sort_ports = [](auto& ports) {
    std::sort(ports.begin(), ports.end(), [](const auto& a, const auto& b) { return std::tie(a.name, a.bits, a.unsign) < std::tie(b.name, b.bits, b.unsign); });
  };
  sort_ports(out.inputs);
  sort_ports(out.outputs);
  if (loop->index_input) {
    out.index = loop_port(*io, *loop->index_input, true);
    if (!out.index) {
      return out;
    }
  }
  if (loop->activation_input) {
    out.activation = loop_port(*io, *loop->activation_input, true);
    if (!out.activation) {
      return out;
    }
  }
  if (loop->next_active_output) {
    out.next_active = loop_port(*io, *loop->next_active_output, false);
    if (!out.next_active) {
      return out;
    }
  }
  for (const auto& carry : node.subnode_group().carries()) {
    auto input = loop_port(*io, carry.input_port(), true);
    auto output = loop_port(*io, carry.output_port(), false);
    if (!input || !output) {
      return out;
    }
    out.carries.emplace_back(std::move(*input), std::move(*output));
  }
  if (out.count == 0) {
    absl::flat_hash_set<uint32_t> carry_outputs;
    for (const auto& carry : node.subnode_group().carries()) {
      carry_outputs.insert(static_cast<uint32_t>(carry.output_port()));
    }
    // With no ordinal there is no value for an observed ordinary body output.
    // Only carried outputs have defined pass-through semantics. Sharing a free
    // sequence-box symbol here would turn two undefined outputs into a false
    // proof, so leave this shape to materialization/refusal.
    for (const auto& edge : node.out_edges()) {
      if (edge.sink.get_master_node() != node && !carry_outputs.contains(static_cast<uint32_t>(edge.driver.get_port_id()))) {
        return out;
      }
    }
  }
  std::sort(out.carries.begin(), out.carries.end(), [](const auto& a, const auto& b) {
    return std::tie(a.first.name, a.second.name, a.first.bits, a.second.bits, a.first.unsign, a.second.unsign)
           < std::tie(b.first.name, b.second.name, b.first.bits, b.second.bits, b.first.unsign, b.second.unsign);
  });
  out.valid = true;
  return out;
}

// Replace one certified compact recurrence by ONE ordinary collapsed call in
// private scratch. The body theorem plus Loop_contract equality justifies this
// sequence-box summary; its external inputs remain bbin obligations and its
// outputs use the existing shared sequence-box symbols. No source graph is
// mutated, and a failed certificate leaves the compact node for the ordinary
// occurrence-materialization fallback below.
bool summarize_certified_loop(const hhds::Node_class& old) {
  auto* graph = old.get_graph();
  auto io = old.get_subnode_io();
  if (graph == nullptr || !io) {
    return false;
  }

  struct Input_edge {
    hhds::Port_id pid;
    hhds::Pin_class driver;
  };
  struct Output_edge {
    hhds::Port_id pid;
    hhds::Pin_class old_driver;
    hhds::Pin_class sink;
  };
  std::vector<Input_edge> inputs;
  std::vector<Output_edge> outputs;
  // `old` is a COMPACT LOOP node, so its carry-in sink is the one pin in the
  // design that legitimately carries TWO drivers -- the seed, and a self edge
  // from its own carry-out meaning "the previous ordinal" (pass/legalize.cpp's
  // sanctioned exception). The `!= old` filter below is exactly what separates
  // them, so this walk must use the PLURAL reader: get_driver_pin() would hand
  // back one of the two with no way to say which, and on the wrong pick the
  // summary Sub loses its carry-in SEED.
  for (auto edge_sink : old.inp_sorted_pins()) {
    for (auto edge_drv : edge_sink.get_driver_pins()) {
      if (edge_drv.get_master_node() != old) {
        inputs.push_back(Input_edge{edge_sink.get_port_id(), edge_drv});
      }
    }
  }
  for (const auto& edge : old.out_edges()) {
    if (edge.sink.get_master_node() != old) {
      outputs.push_back(Output_edge{edge.driver.get_port_id(), edge.driver, edge.sink});
    }
  }

  auto summary = graph_util::create_typed_node(*graph, Ntype_op::Sub);
  summary.set_subnode(io);
  if (graph_util::has_name(old)) {
    summary.set_name(std::string(graph_util::node_name_of(old)));
  }
  if (auto src = old.attr(hhds::attrs::srcid); src.has()) {
    summary.attr(hhds::attrs::srcid).set(src.get());
  }
  absl::flat_hash_set<uint32_t> input_pids;
  for (const auto& input : inputs) {
    input.driver.connect_sink(summary.create_sink_pin(input.pid));
    input_pids.insert(static_cast<uint32_t>(input.pid));
  }
  // Descriptor-provided roles (most importantly the loop index) deliberately
  // have no stored external edge, but an ordinary Sub still must materialize
  // every declared pin: HHDS boundary resolution asks for the pin before it can
  // decide that it is unconnected. The certificate accounts for these roles in
  // Loop_contract, so leaving the summary pin un-driven is intentional.
  for (const auto& decl : io->get_input_pin_decls()) {
    if (input_pids.insert(static_cast<uint32_t>(decl.port_id)).second) {
      (void)summary.create_sink_pin(decl.port_id);
    }
  }
  absl::flat_hash_map<uint32_t, hhds::Pin_class> drivers;
  for (const auto& decl : io->get_output_pin_decls()) {
    auto driver = summary.create_driver_pin(decl.port_id);
    if (decl.bits != 0) {
      graph_util::set_bits(driver, static_cast<int32_t>(decl.bits));
    }
    if (decl.unsign) {
      graph_util::set_unsign(driver);
    } else {
      graph_util::set_sign(driver);
    }
    drivers.emplace(static_cast<uint32_t>(decl.port_id), driver);
  }
  for (const auto& output : outputs) {
    const uint32_t pid = static_cast<uint32_t>(output.pid);
    auto [it, inserted] = drivers.try_emplace(pid);
    if (inserted) {
      it->second = summary.create_driver_pin(output.pid);
      if (const auto bits = graph_util::bits_of(output.old_driver); bits != 0) {
        graph_util::set_bits(it->second, bits);
      }
      if (graph_util::is_unsign(output.old_driver)) {
        graph_util::set_unsign(it->second);
      } else {
        graph_util::set_sign(it->second);
      }
      if (const auto name = graph_util::pin_name_of(output.old_driver); !name.empty()) {
        graph_util::set_pin_name(it->second, std::string(name));
      }
    }
    it->second.connect_sink(output.sink);
  }
  old.del_node();
  return true;
}

struct Loop_candidate {
  hhds::Node_class node;
  Loop_contract contract;
  std::string callee;
  std::string instance;
  bool used = false;
};

std::vector<Loop_candidate> direct_loop_candidates(hhds::Graph* graph) {
  std::vector<Loop_candidate> out;
  if (graph == nullptr) {
    return out;
  }
  for (const auto node : graph->body().nodes()) {
    if (!node.is_loop_subnode()) {
      continue;
    }
    const auto io = node.get_subnode_io();
    out.push_back(Loop_candidate{node, loop_contract(node), io ? def_entity(io->get_name()) : std::string{}, graph_util::default_instance_name(node), false});
  }
  return out;
}

std::vector<std::string> summarize_loop_pairs(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts) {
  auto refs = direct_loop_candidates(ref);
  auto impls = direct_loop_candidates(impl);
  std::vector<std::string> summarized;
  for (auto& r : refs) {
    if (!r.contract.valid) {
      continue;
    }
    std::vector<size_t> exact;
    std::vector<size_t> compatible;
    for (size_t i = 0; i < impls.size(); ++i) {
      const auto& m = impls[i];
      if (m.used || !m.contract.valid || r.callee != m.callee || !(r.contract == m.contract)) {
        continue;
      }
      compatible.push_back(i);
      if (r.instance == m.instance) {
        exact.push_back(i);
      }
    }
    std::optional<size_t> choice;
    if (exact.size() == 1) {
      choice = exact.front();
    } else if (exact.empty() && compatible.size() == 1) {
      choice = compatible.front();
    }
    if (!choice) {
      continue;
    }
    auto& m = impls[*choice];
    const auto rio = r.node.get_subnode_io();
    const auto mio = m.node.get_subnode_io();
    if (!rio || !mio || !collapse_names_def(ref, rio->get_name(), opts) || !collapse_names_def(impl, mio->get_name(), opts)) {
      continue;  // no discharged/pending body theorem: expansion is mandatory
    }
    if (!summarize_certified_loop(r.node) || !summarize_certified_loop(m.node)) {
      continue;
    }
    r.used = true;
    m.used = true;
    summarized.push_back(
        std::format("instance={} body={} P0=descriptor-exact P1=boundary-sequence P2=initial-state P3={}-body-theorem "
                    "P4/P5=ordinal-recurrence count={}",
                    r.instance, r.callee, r.contract.activation ? "activation-guarded" : "unconditional", r.contract.count));
  }
  return summarized;
}

}  // namespace

static Query_result prove_equal_unchecked(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts,
                                          const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  // Both sides declare the same drive masks from here on, so the engines pair them by name like any port.
  if (ref && impl) {
    if (const auto masks = align_release_pairs(*ref, *impl); !masks.empty()) {
      hhds::GraphLibrary ref_scratch, impl_scratch;
      std::shared_ptr<hhds::Graph> ref_top, impl_top;
      std::vector<std::shared_ptr<hhds::Graph>> ref_graphs, impl_graphs;
      if ((!masks.ref.empty() && !copy_loop_scratch(ref, sub_lib, ref_scratch, ref_top, ref_graphs))
          || (!masks.impl.empty() && !copy_loop_scratch(impl, sub_lib, impl_scratch, impl_top, impl_graphs))) {
        Query_result failure;
        failure.unsupported = true;
        failure.detail = "could not copy a design with a released port into private LEC scratch state";
        return failure;
      }
      if (ref_top) {
        apply_release_edits(*ref_top, masks.ref);
      }
      if (impl_top) {
        apply_release_edits(*impl_top, masks.impl);
      }
      auto aligned = opts;
      aligned._final_query = false;
      auto result = prove_equal_unchecked(ref_top ? ref_top.get() : ref, impl_top ? impl_top.get() : impl, aligned, sub_lib);
      result.detail += release_alignment_note(masks);
      return result;
    }
  }
  if (ref && impl && opts.phase == "after_reset" && opts.reset.empty() && opts.reset_cycles > 0) {
    // Normalize only verified physical flop replicas on private graph copies.
    // With a free initial state, or a caller-selected reset, the normal
    // engines must check the original pair under that contract.
    // A reset with mixed polarities across the two designs cannot establish
    // equality of all replicas. Restrict this shortcut to flat designs and
    // an unambiguous primary reset present on both sides.
    const auto reset_ports = [&](hhds::Graph* side, std::map<std::string, std::set<bool>>& polarities) {
      for (auto n : side->body().nodes()) {
        if (n.get_subnode_graph()) {
          return false;
        }
        if (gu::type_op_of(n) != Ntype_op::Flop) {
          continue;
        }
        auto rst = gu::get_driver_of_sink_name(n, "reset_pin");
        if (rst.is_invalid() || rst.is_const() || !gu::is_graph_input_pin(rst)) {
          continue;
        }
        auto polarity = gu::get_driver_of_sink_name(n, "negreset");
        if (!polarity.is_invalid() && !polarity.is_const()) {
          return false;
        }
        const auto name = std::string(gu::pin_name_of(rst));
        if (name.empty()) {
          return false;
        }
        polarities[name].insert(polarity.is_const() && !gu::const_of(polarity).is_known_false());
      }
      return true;
    };
    std::map<std::string, std::set<bool>> polarities;
    const auto fold
        = [&](hhds::Graph* side, hhds::GraphLibrary& library, std::shared_ptr<hhds::Graph>& top, std::vector<std::shared_ptr<hhds::Graph>>& definitions) {
            const auto candidates = gu::reset_replica_sources(*side);
            if (candidates.empty()) {
              return false;
            }
            if (!reset_ports(ref, polarities) || !reset_ports(impl, polarities)) {
              return false;
            }
            for (const auto& [copy, source] : candidates) {
              const auto rst = gu::get_driver_of_sink_name(source, "reset_pin");
              const auto name = std::string(gu::pin_name_of(rst));
              if (polarities[name].size() != 1 || ref->get_input_pin(name).is_invalid() || impl->get_input_pin(name).is_invalid()) {
                return false;
              }
            }
            if (!copy_loop_scratch(side, sub_lib, library, top, definitions)) {
              return false;
            }
            const auto aliases = gu::reset_replica_sources(*top);
            std::vector<hhds::Node_class> copies;
            for (auto n : top->body().nodes()) {
              if (aliases.contains(n.get_debug_nid())) {
                copies.push_back(n);
              }
            }
            for (auto n : copies) {
              auto out = n.get_driver_pin(0), same = aliases.at(n.get_debug_nid()).get_driver_pin(0);
              auto edges = gu::Edge_vec(out.out_edges().begin(), out.out_edges().end());
              for (auto e : edges) {
                e.sink.del_sink(out);
                e.sink.connect_driver(same);
              }
              n.del_node();
            }
            return !copies.empty();
          };
    hhds::GraphLibrary left, right;
    std::shared_ptr<hhds::Graph> a, b;
    std::vector<std::shared_ptr<hhds::Graph>> left_defs, right_defs;
    const bool folded_a = fold(ref, left, a, left_defs), folded_b = fold(impl, right, b, right_defs);
    if (folded_a || folded_b) {
      return prove_equal_unchecked(folded_a ? a.get() : ref, folded_b ? b.get() : impl, opts, sub_lib);
    }
  }
  const auto& selected_profile = solver_profile(opts.profile);
  if (selected_profile.needs_models_off && opts.witness) {
    auto nonmodel = opts;
    nonmodel.witness = false;
    nonmodel._final_query = false;
    auto first = prove_equal(ref, impl, nonmodel, sub_lib);
    if (first.verdict != Verdict::Refuted) {
      return first;
    }
    auto model = opts;
    model.profile = "witness";
    model._final_query = false;
    auto confirmed = prove_equal(ref, impl, model, sub_lib);
    confirmed.cvc5 += first.cvc5;
    confirmed.solve_work += first.solve_work;
    confirmed.detail = "non-model SAT confirmed with witness profile: " + confirmed.detail;
    return confirmed;
  }

  // A Sub port whose driver does not fit it (unfit_sub_ports) must be spelled
  // before anything below inlines the boundary away. Only a side that has one
  // pays for the private copy; every other design skips this after one scan.
  if (!opts._ports_fitted) {
    const bool fit_ref = has_unfit_sub_port(ref);
    const bool fit_impl = has_unfit_sub_port(impl);
    if (fit_ref || fit_impl) {
      hhds::GraphLibrary ref_scratch;
      hhds::GraphLibrary impl_scratch;
      std::shared_ptr<hhds::Graph> ref_top;
      std::shared_ptr<hhds::Graph> impl_top;
      std::vector<std::shared_ptr<hhds::Graph>> ref_graphs;
      std::vector<std::shared_ptr<hhds::Graph>> impl_graphs;
      if ((fit_ref && !copy_loop_scratch(ref, sub_lib, ref_scratch, ref_top, ref_graphs))
          || (fit_impl && !copy_loop_scratch(impl, sub_lib, impl_scratch, impl_top, impl_graphs))) {
        Query_result failure;
        failure.unsupported = true;
        failure.detail = "could not copy a design with an unfit Sub port into private LEC scratch state";
        return failure;
      }
      if (fit_ref) {
        fit_sub_port_widths(ref_graphs, ref_top.get());
      }
      if (fit_impl) {
        fit_sub_port_widths(impl_graphs, impl_top.get());
      }
      Lec_options prepared = opts;
      prepared._ports_fitted = true;
      return prove_equal(fit_ref ? ref_top.get() : ref, fit_impl ? impl_top.get() : impl, prepared, sub_lib);
    }
  }

  // M6 compact-loop certificate. A matched descriptor whose body def is in the
  // hierarchical collapse set becomes one sequence-box summary; all unmatched
  // or unproved-body loops retain the correctness fallback and are materialized
  // in this same private scratch. This also handles activation exactly (the
  // native connectivity view is dependency-only for inactive carry bypasses).
  if (!opts._loop_prepared && (has_native_loops(ref, sub_lib) || has_native_loops(impl, sub_lib))) {
    hhds::GraphLibrary ref_scratch;
    hhds::GraphLibrary impl_scratch;
    std::shared_ptr<hhds::Graph> ref_top;
    std::shared_ptr<hhds::Graph> impl_top;
    std::vector<std::shared_ptr<hhds::Graph>> ref_graphs;
    std::vector<std::shared_ptr<hhds::Graph>> impl_graphs;
    if (!copy_loop_scratch(ref, sub_lib, ref_scratch, ref_top, ref_graphs) || !copy_loop_scratch(impl, sub_lib, impl_scratch, impl_top, impl_graphs)) {
      Query_result failure;
      failure.unsupported = true;
      failure.detail = "could not copy compact-loop definitions into private LEC scratch state";
      return failure;
    }
    ref_graphs = unresolved_loop_graphs(ref_top, opts);
    impl_graphs = unresolved_loop_graphs(impl_top, opts);
    auto certificates = summarize_loop_pairs(ref_top.get(), impl_top.get(), opts);
    // A failed parent theorem does not discard discharged grandchildren. Find
    // the corresponding unresolved definitions and retain their local loop
    // certificates while the remaining parent logic propagates upward.
    // Index the impl side by entity once: the pairing is by unique entity name,
    // so a per-ref linear rescan re-derived the same table for every definition.
    absl::flat_hash_map<std::string, std::pair<std::shared_ptr<hhds::Graph>, size_t>> impl_by_entity;
    for (const auto& mg : impl_graphs) {
      if (mg == impl_top) {
        continue;
      }
      auto& slot = impl_by_entity[def_entity(mg->get_name())];
      slot.first = mg;
      ++slot.second;
    }
    for (const auto& rg : ref_graphs) {
      if (rg == ref_top) {
        continue;
      }
      const auto it = impl_by_entity.find(def_entity(rg->get_name()));
      if (it != impl_by_entity.end() && it->second.second == 1) {
        auto nested = summarize_loop_pairs(rg.get(), it->second.first.get(), opts);
        certificates.insert(certificates.end(), nested.begin(), nested.end());
      }
    }
    if (!graph_util::materialize_occurrences_all(ref_graphs, "pass.lec") || !graph_util::materialize_occurrences_all(impl_graphs, "pass.lec")) {
      Query_result failure;
      failure.unsupported = true;
      failure.detail = "could not realize uncertified compact-loop occurrences in private LEC scratch state";
      return failure;
    }
    fit_sub_port_widths(ref_graphs, ref_top.get());
    fit_sub_port_widths(impl_graphs, impl_top.get());
    Lec_options prepared = opts;
    prepared._loop_prepared = true;
    prepared._final_query = false;
    Cvc5_stats acc;
    Query_result res = prove_equal_impl(ref_top.get(), impl_top.get(), prepared, sub_lib, opts.stats ? &acc : nullptr);
    res.cvc5 += acc;
    res.loop_certificates = std::move(certificates);
    if (!res.loop_certificates.empty()) {
      res.detail += std::format("; loop certificate: {} matched compact recurrence(s) summarized without ordinal expansion", res.loop_certificates.size());
    }
    return res;
  }

  Cvc5_stats acc;
  Query_result res = prove_equal_impl(ref, impl, opts, sub_lib, opts.stats ? &acc : nullptr);
  // MERGE, never assign. Under engine=auto `res` already carries the forked
  // CHILD's deserialized stats while THIS process constructed no Solver at all,
  // so `res.cvc5 = acc` would erase the entire run's numbers.
  res.cvc5 += acc;
  return res;
}

Query_result prove_equal(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  try {
    // The lease is inside the try: the job manager's shared lease table can
    // throw std::bad_alloc too (its first use maps it).
    // A nested process (a racer, an isolated worker) already runs on its
    // blocked parent's capacity (Job_manager::nested), even when time slicing
    // gave it the race's inherited token instead of a lease.
    auto& manager = livehd::Job_manager::global();
    livehd::Job_slot slot;
    if (!manager.owns_slot() && !manager.nested()) {
      slot = manager.acquire(livehd::Job_class::formal_arm, solver_job_units(ref, impl, opts.engine == "ind" ? 1 : opts.bound, &opts, sub_lib), 0);
      if (!slot) {
        Query_result result;
        result.verdict = Verdict::Undecided;
        result.engine = opts.engine;
        result.detail = "work_budget exhausted while queued for a query";
        result.budget_killed = true;
        if (is_sampled(opts.effort)) {
          result.sampling.requested = opts.effort;
        }
        return result;
      }
    }
    Query_result first = prove_equal_unchecked(ref, impl, opts, sub_lib);
    // formal.lec.valid_qualified (default on) relates a fluid-flop payload only
    // under its valid. That relation is weaker than full equality, so it proves
    // designs whose empty flops hold different garbage, but it loses a proof where
    // an output reads a payload while invalid and full equality was inductive
    // (lhd/tests/lhd_fflop_test: Verilog fflop.v vs the Pyrope fluid stages).
    // When the qualification was applied and the result is not an unbounded proof
    // (and not a refutation: BMC never qualifies state), re-solve once with full
    // equality and keep the better verdict, so the option only adds proofs.
    const bool qualified = (opts.valid_qualified || !opts.state_guards.empty()) && first.detail.find("valid-qualified state:") != std::string::npos;
    const bool full = first.verdict == Verdict::Proven && !first.bounded;
    const bool expired = opts._work_end != livehd::work_clock::time_point{} && livehd::work_clock::now() >= opts._work_end;
    // Only a run that finished without an unbounded proof earns it: a timed-out or
    // wall-killed run would spend its whole budget a second time.
    if (qualified && !full && first.verdict != Verdict::Refuted && !first.unsupported && !first.nothing_compared && !expired && !first.budget_killed
        && !first.ind_budget_killed && !is_sampled(opts.effort)) {
      Lec_options strict = opts;
      strict.valid_qualified = false;
      strict.state_guards.clear();
      Query_result second = prove_equal_unchecked(ref, impl, strict, sub_lib);
      const auto rank = [](const Query_result& r) {
        if (r.verdict == Verdict::Refuted) {
          return 3;
        }
        if (r.verdict == Verdict::Proven) {
          return r.bounded ? 1 : 2;
        }
        return 0;
      };
      if (rank(second) > rank(first)) {
        second.detail = "full payload equality (the valid-qualified relation was not inductive): " + second.detail;
        second.cvc5 += first.cvc5;
        second.solve_work += first.solve_work;
        return second;
      }
      first.detail += "; full payload equality was not better";
      first.cvc5 += second.cvc5;
      first.solve_work += second.solve_work;
    }
    return first;
  } catch (const std::bad_alloc& e) {
    // The encoder or a solver outgrew the memory backstop: TIMEOUT-memory.
    Query_result result;
    result.verdict = Verdict::Undecided;
    result.engine = opts.engine;
    result.detail = out_of_memory_detail("the " + opts.engine + " engine", e.what());
    if (is_sampled(opts.effort)) {
      result.sampling.requested = opts.effort;
    }
    return result;
  } catch (const Solver_deadline& error) {
    Query_result result;
    result.verdict = Verdict::Undecided;
    result.engine = opts.engine;
    result.budget_killed = true;
    result.detail = error.what();
    if (is_sampled(opts.effort)) {
      result.sampling.requested = opts.effort;
    }
    return result;
  }
}

namespace {

// Fork ONE isolated worker running safe_prove_equal under `opts` and read its
// serialized result back. `died` is set when the child produced NO valid result
// (crash, memory-backstop / OOM kill, hard abort — never a normal verdict), and
// `why` then decodes the wait status so the caller can say WHAT killed it
// instead of a bare "no valid result".
// `worker_killed` records work-budget exhaustion at admission. A
// measured memory overrun has its own TIMEOUT-memory diagnostic.
Query_result spawn_isolated_worker(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                                   bool& died, std::string& why, bool& worker_killed) {
  died = false;
  worker_killed = false;
  why.clear();
  const auto t0 = livehd::work_clock::now();
  auto& manager = livehd::Job_manager::global();
  livehd::Job_manager::Yield parent_slot(manager);
  const auto deadline = opts._work_end != livehd::work_clock::time_point{} ? opts._work_end
                        : opts.work_budget > 0                             ? t0 + std::chrono::seconds(opts.work_budget)
                                                                           : livehd::work_clock::time_point{};
  // The worker replaces its caller, which waits for it. In a nested process
  // that caller already runs on its own parent's capacity, so the worker takes
  // a free slot when there is one and otherwise inherits that capacity
  // (Job_manager::nested); only a top-level caller queues for admission.
  const uint64_t worker_units = solver_job_units(ref, impl, opts.bound, &opts, sub_lib);
  auto lease = manager.nested() ? manager.try_acquire(livehd::Job_class::formal_arm, worker_units, 0, false)
                                : manager.acquire(livehd::Job_class::formal_arm, worker_units, 0);
  if (!lease && !manager.nested()) {  // admission refused outright (never a wait that times out)
    Query_result out;
    out.verdict = Verdict::Undecided;
    out.detail = "work_budget exhausted: no worker admitted";
    out.engine = opts.engine;
    out.elapsed_work = now_ms(t0);
    if (is_sampled(opts.effort)) {
      out.sampling.requested = opts.effort;
    }
    worker_killed = true;
    return out;
  }
  int p[2];
  if (::pipe(p) != 0) {
    Lec_options fallback = opts;
    fallback.partitions = 1;
    return safe_prove_equal(ref, impl, fallback, sub_lib);
  }
  const pid_t parent = ::getpid();
  pid_t c = ::fork();
  if (c < 0) {
    ::close(p[0]);
    ::close(p[1]);
    Lec_options fallback = opts;
    fallback.partitions = 1;
    return safe_prove_equal(ref, impl, fallback, sub_lib);
  }
  if (c == 0) {
    lease.adopt(::getpid());
    race_detail::enter_worker(parent);
    ::close(p[0]);
    // Nothing may unwind out of the child (it would run the caller's code as a
    // second process): an escape exits with a code child_death_cause decodes.
    try {
      Lec_options worker = opts;
      worker._isolated_worker = true;
      worker._work_end = deadline;
      worker.partitions = 1;
      const int64_t work0 = livehd::work_clock::units();
      const auto send = [&](const Query_result& r) {
        std::string body = serialize_result(r);
        const int64_t spent = livehd::work_clock::units() - work0;  // charged to the parent below
        body.append(reinterpret_cast<const char*>(&spent), sizeof spent);
        std::string blob = frame_blob(body);
        if (file_utils::write_all(p[1], blob)) {
          ::_exit(kChildExitException);
        }
        ::close(p[1]);
        ::_exit(0);
      };
      // Statistics are collected when the solver is destroyed, so such a run returns normally.
      worker._final_query = is_sampled(opts.effort) && !opts.stats;
      g_worker_deliver = {::getpid(), send};
      race_detail::maybe_test_stall(opts.engine == "bmc" ? 1 : 0);  // counted as the worker's work
      send(safe_prove_equal(ref, impl, worker, sub_lib));
    } catch (const std::bad_alloc&) {
      ::_exit(kChildExitBadAlloc);
    } catch (...) {
      ::_exit(kChildExitException);
    }
    ::_exit(kChildExitException);  // send() never returns
  }
  lease.adopt(c);
  ::setpgid(c, c);
  ::close(p[1]);
  // The clock limits work, not wall time. Wake periodically even when
  // the worker is silent to enforce the sampled process-tree ceiling.
  bool memory_exhausted = false;
  std::string blob;
  char buf[8192];
  while (true) {
    if (livehd::cost::process_tree_over_budget()) {
      race_detail::kill_tree(c);
      memory_exhausted = true;
      break;
    }
    struct pollfd pfd{p[0], POLLIN, 0};
    const int pr = ::poll(&pfd, 1, 100);
    if (pr == 0 || (pr < 0 && errno == EINTR)) {
      continue;
    }
    ssize_t n = ::read(p[0], buf, sizeof(buf));
    if (n > 0) {
      blob.append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  ::close(p[0]);
  int status = 0;
  struct rusage usage{};
  while (::wait4(c, &status, 0, &usage) < 0 && errno == EINTR) {
  }
  race_detail::complete_lease(lease, status, usage);
  manager.reap_tree(c);
  Query_result out;
  std::string_view payload;
  int64_t worker_spent = 0;
  if (!memory_exhausted && unframe_blob(blob, payload) && payload.size() >= sizeof worker_spent) {
    std::memcpy(&worker_spent, payload.data() + payload.size() - sizeof worker_spent, sizeof worker_spent);
    payload.remove_suffix(sizeof worker_spent);
    livehd::work_clock::charge(worker_spent);  // the worker's work counts against the caller's allowance
  } else {
    payload = {};
  }
  if (payload.empty() || !deserialize_result(payload, out)) {
    died = true;
    if (memory_exhausted) {
      why = "out of memory: isolated solver process tree exceeded lhd.ram_max_gb";
    } else {
      // A lone worker inherits the whole memory budget (one sibling). An
      // out-of-memory death -- the RLIMIT_AS backstop, the OS OOM killer, a
      // caught std::bad_alloc -- says "out of memory" (TIMEOUT-memory); any
      // other death is an engine crash (REFUTED-unexplained, a bug to report).
      why = child_death_cause(status, usage, 1, false);
    }
    if (!blob.empty()) {
      why += " after " + std::to_string(blob.size()) + " partial byte(s)";
    }
    out = Query_result{};
    out.verdict = Verdict::Undecided;
    out.engine = "isolated-worker";
    if (is_sampled(opts.effort)) {
      out.sampling.requested = opts.effort;
    }
    out.detail = "isolated proof worker died: " + why;
    out.elapsed_work = now_ms(t0);
    return out;
  }
  if (out.elapsed_work < 0) {
    out.elapsed_work = now_ms(t0);
  }
  return out;
}

}  // namespace

static Query_result run_sampled_portfolio(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& original,
                                          const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  auto opts = original;
  const auto start = livehd::work_clock::now();
  if (opts._work_end == livehd::work_clock::time_point{} && opts.work_budget > 0) {
    opts._work_end = start + std::chrono::seconds(opts.work_budget);
  }
  const auto arms = parse_portfolio(opts.portfolio);
  auto run = [&](int i) {
    auto one = opts;
    one.engine = "bmc";
    one.profile = arms[i].profile;
    one.portfolio = "auto";
    one.partitions = 1;
    one.split = "none";
    const auto t0 = livehd::work_clock::now();
    auto result = safe_prove_equal(ref, impl, one, sub_lib);
    result.elapsed_work = now_ms(t0);
    return result;
  };
  auto race = fork_race<Query_result>(
      static_cast<int>(arms.size()), run, serialize_result, deserialize_result,
      [&](int, const Query_result& r) {
        return r.verdict == Verdict::Refuted || r.verdict == Verdict::Proven || (r.tested && r.sampling.vectors >= effort_vectors(opts.effort));
      },
      race_deadline_ms(opts), 0, solver_job_units(ref, impl, opts.bound, &opts, sub_lib));
  if (!race.forked) {
    return run(0);
  }
  Query_result best;
  best.verdict = Verdict::Undecided;
  best.sampling.requested = opts.effort;
  best.detail = "work_budget exhausted (sampled portfolio allowance)";
  if (race.winner >= 0) {
    best = race.results[race.winner];
  } else {
    bool adopted = false;
    for (const auto& r : race.results) {
      if (r.sampling.vectors > best.sampling.vectors || r.unsupported || r.nothing_compared) {
        best = r;
        adopted = true;
      }
    }
    // No arm produced anything to adopt: name every arm that DIED (out of
    // memory / crash) instead of reporting a bare wall-deadline timeout.
    for (size_t i = 0; !adopted && i < race.death.size(); ++i) {
      if (!race.death[i].empty()) {
        best.detail += "; arm " + arms[i].profile + " died: " + race.death[i];
      }
    }
  }
  // Coverage is from one sampler only. Different profiles racing the same
  // restricted queries must not multiply the reported testing work.
  best.cvc5 = {};
  best.solve_work = 0;
  for (size_t i = 0; i < arms.size(); ++i) {
    const auto& r = race.results[i];
    best.cvc5 += r.cvc5;
    best.solve_work += r.solve_work;
    best.arms.push_back(
        {"bmc", arms[i].profile, vname(r), race.arm_ms[i], race.winner == static_cast<int>(i), race.started[i] && !race.done[i], race.queued[i]});
  }
  best.elapsed_work = now_ms(start);
  return best;
}

static Query_result prove_equal_isolated_unchecked(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts,
                                                   const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  if (is_sampled(opts.effort) && opts.portfolio != "auto") {
    return run_sampled_portfolio(ref, impl, opts, sub_lib);
  }

  if (opts.engine == "auto" || (!is_sampled(opts.effort) && opts.portfolio != "auto")) {
    // Split BEFORE starting a worker. Killing induction must leave a live
    // dispatcher that can start BMC; killing a combined ladder loses both.
    return run_auto_portfolio(ref, impl, opts, sub_lib);
  }
  bool died = false;
  std::string why;
  bool worker_killed = false;
  auto r = spawn_isolated_worker(ref, impl, opts, sub_lib, died, why, worker_killed);
  if (worker_killed) {
    r.budget_killed = true;
    r.ind_budget_killed = opts.engine == "ind";
  }
  return r;
}

Query_result prove_equal_isolated(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  // Parent-side allocations (the dispatcher, a fork-failure in-process fallback,
  // the job manager's shared lease table) can exhaust the memory backstop too:
  // that is TIMEOUT-memory, never a crash.
  try {
    return prove_equal_isolated_unchecked(ref, impl, opts, sub_lib);
  } catch (const std::bad_alloc& e) {
    Query_result r;
    r.verdict = Verdict::Undecided;
    r.engine = opts.engine;
    r.detail = out_of_memory_detail("the lec dispatcher", e.what());
    return r;
  }
}

Query_result int_blast_retry(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, Query_result first,
                             const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib, bool isolated) {
  if (opts._work_end != livehd::work_clock::time_point{} && livehd::work_clock::now() >= opts._work_end) {
    return first;
  }

  for (const auto& arm : first.arms) {
    if (arm.profile == "intblast") {
      return first;
    }
  }

  // Only a SOLVER give-up earns the retry: unsupported/nothing-compared
  // decided nothing and no re-solve can change them (same encoder, same design),
  // so re-spending min_work there would be pure waste.
  // A single engine that exhausted its budget (even during encoding) has no
  // solver give-up to retry. In a portfolio, a BMC-only timeout still leaves
  // a genuine induction give-up eligible for the retry.
  const bool single_engine = opts.engine != "auto" && opts.portfolio == "auto";
  if (is_sampled(opts.effort) || opts.int_blast != "auto" || first.verdict != Verdict::Undecided || first.unsupported || first.nothing_compared
      || first.ind_budget_killed || (single_engine && first.budget_killed)) {
    return first;
  }
  // The min_work floor is the retry's WHOLE budget (the user's soft total is
  // already spent — this mirrors the per-unit floor philosophy: a query with no
  // verdict yet earns one bounded real attempt, never an unbounded one). The
  // measured int-blast wins (reassociated/distributed/commuted multiplies that
  // bit-blasting cannot finish) land in <1s, so the floor is generous.
  Lec_options o2 = opts;
  o2.int_blast = "iand";
  o2._int_blast_auto = true;
  if (solver_profile(o2.profile).pure_bv_only) {
    o2.profile = "internal";  // an eager (pure-BV) profile cannot take an int-blasted query
  }
  o2.work_budget = std::max(1, opts.min_work);
  o2.min_work = std::max(1, opts.min_work);
  o2._bmc_reserved_work = 0;
  Query_result r2 = isolated ? prove_equal_isolated(ref, impl, o2, sub_lib) : prove_equal(ref, impl, o2, sub_lib);
  if (r2.verdict == Verdict::Undecided) {
    // Keep the BV result: its detail names the real bottleneck, and the retry's
    // Unknown adds nothing (int-blast lands in undecidable nonlinear arithmetic
    // on mask/extract/memory-heavy cones, so its give-up is the EXPECTED case).
    first.detail += "; int-blast retry (iand, " + std::to_string(o2.work_budget) + "s) also undecided";
    first.cvc5 += r2.cvc5;  // the retry really ran (lhd.stats)
    first.solve_work += r2.solve_work;
    return first;
  }
  r2.detail = "int-blast retry (BV gave up; re-solved as unbounded integers at " + std::to_string(o2.work_budget) + "s): " + r2.detail;
  r2.cvc5 += first.cvc5;  // the BV leg's effort was still spent
  r2.solve_work += first.solve_work;
  return r2;
}

std::vector<std::string> held_reset_inputs(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts) {
  Io_name_map<bool> ins;
  for (auto* g : {ref, impl}) {
    for (const auto& d : g->get_io()->get_input_pin_decls()) {
      ins[d.name] = true;
    }
  }
  Lec_options run = opts;
  run.phase = "after_reset";
  std::vector<std::string> names;
  for (const auto& [name, low] : detect_resets(run, ins, {ref, impl})) {
    (void)low;
    names.emplace_back(name);
  }
  return names;
}

// ── single-design property BMC ───────────────────────────────────
// Mirrors the prove_equal bmc branch's unroll (reset detection, phases,
// fresh-var state pinning, bank hold) simplified to ONE design, with the solve
// restructured: instead of one monolithic OR + one
// checkSat, each fproperty obligation is checked per cycle as a retractable
// checkSatAssuming, and every proven obligation is immediately re-asserted as
// a fact (a "frontier assume" — an entailed fact, so it prunes the search for
// everything checked after it without ever masking a violation). A timeout
// therefore costs one obligation at one cycle, not the run. The single-design
// helpers below are deliberate simplified COPIES of prove_equal's in-function
// lambdas (no cross-design width unification / correspondence); sharing them
// is a follow-up refactor, not worth destabilizing prove_equal for.
namespace {

// "\x04guard:<occ>" — R1 Phase 2. The RAW antecedent of a property written
// inside an `if`/`match` arm, emitted alongside its "\x04prop:<occ>" so the
// obligation's guard can be tested for satisfiability. Diagnostic only; the
// obligation itself already carries the folded `guard implies cond`.
std::optional<int> parse_guard_key(std::string_view name) {
  constexpr std::string_view pfx{"\x04guard:", 7};
  if (name.substr(0, pfx.size()) != pfx) {
    return std::nullopt;
  }
  std::string_view occ_s = name.substr(pfx.size());
  if (occ_s.empty()) {
    return std::nullopt;
  }
  int occ = 0;
  for (char c : occ_s) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    occ = occ * 10 + (c - '0');
  }
  return occ;
}

// Rule-F verify cache key: hash the exact asserted SMT encoding accumulated for
// this cycle plus the obligation term. This is deliberately downstream of the
// encoder; any semantic encoding change changes the serialized terms, while the
// cache-wide formal source salt handles changes that preserve their spelling.
std::string verify_obligation_key(const std::vector<cvc5::Term>& assertions, const cvc5::Term& bad, const Lec_options& opts, const std::string& scope) {
  namespace hu = livehd::hash_util;
  uint64_t h0 = hu::kFnv1a64_offset;
  uint64_t h1 = hu::kFnv1a64_prime ^ 0x9e3779b97f4a7c15ULL;
  auto mix = [&](std::string_view s) {
    h0 = (hu::fnv1a64(s, h0) ^ 0xffU) * hu::kFnv1a64_prime;  // 0xff = term boundary
    h1 = hu::combine64(h1, hu::fnv1a64(s) ^ s.size());       // independent second lane
  };
  // v3: per-scope assume scoping — a block's assumes are now asserted as
  // `act => holds`, so the serialized assertion set changed shape AND the same
  // assertion set can now mean different things depending on which scope's act
  // is forced. The scope therefore joins the key, and the bump keeps v2 stores
  // (recorded when every block's assumes bound globally) inert.
  mix("verify-obligation-v3");
  mix(scope);
  mix(opts.solver);
  mix(opts.phase);
  mix(opts.reset);
  mix(std::to_string(opts.reset_cycles));
  // The assertion SET, not its sequence: the terms arrive in the order the
  // encoder walked the design's state, and that order comes from per-process
  // randomized hash containers — MEASURED on a two-register sidecar, three
  // identical warm runs hit 0, 2 and 1 of its 2 obligations. An obligation
  // does not depend on the order its hypotheses were stated in.
  std::vector<std::string> hyps;
  hyps.reserve(assertions.size());
  for (const auto& a : assertions) {
    hyps.push_back(a.toString());
  }
  std::sort(hyps.begin(), hyps.end());
  for (const auto& h : hyps) {
    mix(h);
  }
  mix(bad.toString());
  auto key = std::format("verify:{:016x}{:016x}", h0, h1);
  // LHD_FORMAL_KEY_DUMP=<file>: append the serialized obligation behind each
  // key, so two runs that should have hit can be diffed term by term.
  if (const char* dump = livehd::debug::env<"LHD_FORMAL_KEY_DUMP">(); dump != nullptr && *dump != '\0') {
    if (std::ofstream f(dump, std::ios::app); f) {
      f << "== " << key << " scope=" << scope << "\n";
      for (const auto& h : hyps) {
        f << "  H " << h << "\n";
      }
      f << "  BAD " << bad.toString() << "\n";
    }
  }
  return key;
}

}  // namespace

// The real property engine. `acc` is the caller-owned cvc5 statistics
// accumulator (lhd.stats), NULL when stats are off -- see prove_equal_impl's
// note; the public prove_properties() wrapper below owns it and merges.
namespace {
struct Cached_run {
  Verify_result r;
  std::vector<std::string> hits;    // keys verify_cache_lookup answered true
  std::vector<std::string> stores;  // keys passed to verify_cache_store
};
const std::function<std::string(const Cached_run&)> ser_cached = [](const Cached_run& c) {
  std::string out;
  for (const auto* keys : {&c.hits, &c.stores}) {
    out += std::to_string(keys->size()) + "\n";
    for (const auto& k : *keys) {
      out += std::to_string(k.size()) + "\n";
      out += k;
    }
  }
  out += serialize_verify(c.r);
  return out;
};
const std::function<bool(std::string_view, Cached_run&)> deser_cached = [](std::string_view b, Cached_run& c) {
  auto take_num = [&b](size_t& v) -> bool {
    const auto nl = b.find('\n');
    if (nl == std::string_view::npos || nl == 0) {
      return false;
    }
    v = 0;
    for (char ch : b.substr(0, nl)) {
      if (ch < '0' || ch > '9') {
        return false;
      }
      v = v * 10 + static_cast<size_t>(ch - '0');
    }
    b.remove_prefix(nl + 1);
    return true;
  };
  for (auto* keys : {&c.hits, &c.stores}) {
    size_t nkeys = 0;
    if (!take_num(nkeys)) {
      return false;
    }
    keys->clear();
    for (size_t k = 0; k < nkeys; ++k) {
      size_t len = 0;
      if (!take_num(len) || len > b.size()) {
        return false;
      }
      keys->emplace_back(b.substr(0, len));
      b.remove_prefix(len);
    }
  }
  return deserialize_verify(b, c.r);
};
}  // namespace
namespace {
// The aggregate verdict of a verify run from its per-obligation verdicts (the
// single-strategy tail and every strategy merge share it):
//   * a refuted assert, or a refuted CHECKED assume -> Refuted (a free blackbox
//     output in the trace does not change that: cex_free_box only discloses it);
//   * an encoder refusal -> Undecided (REFUTED-unsupported);
//   * no assert obligation at all, with no checked assume left open and no
//     contradictory scope -> Proven with nothing_to_check (REFUTED-vacuous at
//     the top level: a check that checked nothing is a sign of a problem, never
//     a silent full proof);
//   * an open assert or a contradictory scope -> Undecided;
//   * else Proven (bounded unless every assert survived induction).
// An unproven checked assume is unused, not a run-degrader, once an assert exists.
void aggregate_verify_verdict(Verify_result& v) {
  v.n_assumes = 0;
  bool any_refuted = false, any_open = false, open_assume = false;
  int n_asserts = 0;
  for (const auto& pr : v.props) {
    if (pr.kind == "assume") {
      ++v.n_assumes;
      if (is_unchecked_assume_class(pr.aclass)) {
        continue;
      }
      if (pr.verdict == Verdict::Refuted && !is_candidate_message(pr.msg)) {
        any_refuted = true;  // a refuted checked assume is a hard error (P1)
      } else if (pr.verdict != Verdict::Proven) {
        open_assume = true;
      }
      continue;
    }
    ++n_asserts;
    if (pr.verdict == Verdict::Refuted) {
      any_refuted = true;
    } else if (pr.verdict != Verdict::Proven) {
      any_open = true;
    }
  }
  v.nothing_to_check = false;
  if (any_refuted) {
    v.verdict = Verdict::Refuted;  // incl. a refuted internal assume with zero asserts
  } else if (v.unsupported) {
    v.verdict = Verdict::Undecided;
  } else if (n_asserts == 0) {
    v.nothing_to_check = !v.vacuous && !open_assume;
    v.verdict = v.nothing_to_check ? Verdict::Proven : Verdict::Undecided;
  } else if (any_open || v.vacuous) {
    v.verdict = Verdict::Undecided;
  } else {
    v.verdict = Verdict::Proven;
  }
  if (v.verdict != Verdict::Refuted) {
    v.cex_free_box = false;
  }
}
}  // namespace

namespace {
struct Use_array_theory {};
}  // namespace

static Verify_result prove_properties_impl(hhds::Graph* design, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                                           const std::vector<Monitor>* monitors, Cvc5_stats* acc, bool expand_arrays = true) try {
  const auto t0 = livehd::work_clock::now();
  Verify_result res;
  res.detail = "solver=cvc5 (bmc property engine, phase=" + opts.phase + ")";
  if (opts.solver != "cvc5") {
    res.detail += "; solver backend '" + opts.solver + "' not built for verify (cvc5 only): the selected solver cannot check this "
                  "functionality";
    return res;
  }

  // ── verify portfolio (engine=auto, F3) ─────────────────────────────────────
  // Race two whole-run STRATEGIES as forked children over the shared fork_race
  // harness, then merge per-obligation firsts:
  //   bmc-first  = today's ladder at the full bound (deep BMC + the V3 induction
  //                rung on the bounded-proven survivors). Catches shallow/mid
  //                reachable bugs and gives the deepest bounded proofs.
  //   ind-first  = the same code at a SHALLOW bound: a deep-state obligation's
  //                per-cycle cone stays small, so it reaches proven_to at the
  //                base cycle and the induction rung promotes it to UNBOUNDED
  //                without the deep unroll that times bmc-first out.
  // Per obligation take the strongest verdict (Refuted > unbounded-Proven >
  // bounded-Proven > Unknown); the trust asymmetry (a reachable BMC refute, an
  // unbounded k-induction proof) is sound from either strategy. Must fork BEFORE
  // any cvc5 TermManager exists, so this is the first dispatch. Compile tier and
  // the recursive strategy calls use engine=bmc, so they never re-enter here.
  if (opts.engine == "auto") {
    constexpr int kIndFirstBound = 1;  // minimal k=1 base case
    auto run_strategy = [&](int i) -> Verify_result {
      Lec_options o = opts;
      o.engine = "bmc";
      if (i == 1 && o.bound > kIndFirstBound) {
        o.bound = kIndFirstBound;  // ind-first: shallow base case
      }
      if (i == 1) {
        // The cross-version reuse store (formal.reuse, one directory per
        // property) belongs to bmc-first alone: two concurrent strategies
        // read and rewrote the same answer.txt, so whether bmc-first saw the
        // previous version or its sibling's same-run answer depended on which
        // process got there first (nondeterministic reuse_by).
        o.reuse_dir.clear();
      }
      return prove_properties(design, o, sub_lib, monitors);
    };
    // Cancel the sibling only when a strategy has settled EVERY assert obligation
    // definitively-forever (a reachable refute or an unbounded induction proof) —
    // both are sound to trust standalone; a merely bounded-Proven is not.
    auto trust = [](int, const Verify_result& r) -> bool {
      if (r.props.empty()) {
        return false;
      }
      int n_asserts = 0;
      for (const auto& p : r.props) {
        if (p.kind == "assume") {
          continue;
        }
        ++n_asserts;
        const bool settled = p.verdict == Verdict::Refuted || (p.verdict == Verdict::Proven && p.unbounded);
        if (!settled) {
          return false;
        }
      }
      return n_asserts > 0;
    };
    // The fork race gives parallelism + early cancel, but each child accumulates
    // its verdict-cache entries in copy-on-write process memory that is lost on
    // exit. So when a verdict cache is active, run the two strategies SEQUENTIALLY
    // (bmc-first, then ind-first only if bmc-first left something open), each in
    // its own wall-bounded forked worker that ships its cache traffic back so it
    // lands in the caller's store; otherwise race them as forked children (cvc5
    // instances never run concurrently in threads).
    const bool cache_active = static_cast<bool>(opts.verify_cache_store) || static_cast<bool>(opts.verify_cache_lookup);
    Verify_result A, B;  // A = bmc-first, B = ind-first
    int winner = -1;
    std::string death[2];  // why a strategy's child died without a result ("" = it did not)
    // A verify strategy may legitimately overshoot formal.work_budget by one
    // min_work floor PER unsettled obligation (Lec_options::min_work),
    // so its wall deadline scales with the obligation count
    // (verify_race_deadline_ms) and is never tighter than the isolated
    // worker's timeout x hard_timeout_mult backstop. Still a hard wall: a
    // strategy stuck in cvc5 preprocessing can no longer hold the run forever.
    // The unit count is an UPPER bound (every fproperty occurrence of the
    // design and of each monitor, assumes included -- a checked assume is an
    // obligation too); over-counting only loosens a backstop, while
    // under-counting killed ind-first mid-ladder and threw away its
    // unbounded induction proofs. The deadline bounds ONE strategy: the race
    // runs both under it concurrently, the cache-active path back to back.
    int n_units = 0;
    if (race_deadline_ms(opts) > 0) {
      auto count_props = [](hhds::Graph* gg) {
        int n = 0;
        for (auto node : gg->grouped_hierarchy().nodes()) {  // a count: order-free
          if (graph_util::type_op_of(node) != Ntype_op::Sub) {
            continue;
          }
          auto sio = node.get_subnode_io();
          if (sio != nullptr && sio->get_name() == graph_util::fproperty_module_name) {
            ++n;
          }
        }
        return n;
      };
      n_units = count_props(design);
      if (monitors != nullptr) {
        for (const auto& m : *monitors) {
          if (m.graph != nullptr) {
            n_units += count_props(m.graph);
          }
        }
      }
    }
    const long long verify_deadline = verify_race_deadline_ms(opts, n_units);
    uint64_t strategy_units = solver_job_units(design, design, opts.bound, &opts, sub_lib) / 2;
    if (monitors) {
      for (const auto& monitor : *monitors) {
        if (monitor.graph) {
          strategy_units += solver_job_units(monitor.graph, monitor.graph, opts.bound, &opts, sub_lib) / 2;
        }
      }
    }
    if (!cache_active) {
      auto race = fork_race<Verify_result>(2, run_strategy, serialize_verify, deserialize_verify, trust, verify_deadline, 0, strategy_units);
      if (!race.forked) {
        // fork unavailable: run bmc-first only (== today's single-strategy ladder).
        Lec_options o = opts;
        o.engine = "bmc";
        Verify_result r = prove_properties(design, o, sub_lib, monitors);
        r.detail = "auto verify (sequential, fork unavailable): " + r.detail;
        return r;
      }
      winner = race.winner;
      A = std::move(race.results[0]);
      B = std::move(race.results[1]);
      death[0] = race.death[0];
      death[1] = race.death[1];
    } else {
      // Sequential, but each strategy still runs in its OWN forked, wall-bounded
      // worker (a one-racer fork_race under the same per-strategy deadline):
      // in-process, a cvc5 preprocessing step or one eager CaDiCaL solve held
      // every `--workdir` run (the verdict cache is on by default there) past
      // formal.work_budget without bound, and the same command got a different wall
      // guarantee -- and verdict -- than without a workdir. The worker records
      // its verify_cache_store keys instead of storing them (a child's stores
      // die with its copy-on-write memory) and the keys its lookups HIT (the
      // cache's hit tally lives in the parent too), and ships both back with its
      // result; the parent replays them into the real cache BEFORE forking
      // ind-first, so ind-first still hits bmc-first's proofs. A killed worker
      // ships nothing: its proofs are only cache misses next run, never a verdict.
      const std::function<bool(int, const Cached_run&)> no_sibling = [](int, const Cached_run&) { return false; };
      auto run_cached = [&](int i) -> Verify_result {
        const std::function<Cached_run(int)> work = [&](int) {
          Cached_run c;
          Lec_options o = opts;
          o.engine = "bmc";
          if (i == 1 && o.bound > kIndFirstBound) {
            o.bound = kIndFirstBound;  // ind-first: shallow base case (== run_strategy)
          }
          if (i == 1) {
            o.reuse_dir.clear();  // the reuse store is bmc-first's alone (== run_strategy)
          }
          if (opts.verify_cache_lookup) {
            o.verify_cache_lookup = [&c, &opts](std::string_view key) {
              const bool hit = opts.verify_cache_lookup(key);
              if (hit) {
                c.hits.emplace_back(key);
              }
              return hit;
            };
          }
          if (opts.verify_cache_store) {
            o.verify_cache_store = [&c](std::string key) { c.stores.push_back(std::move(key)); };
          }
          c.r = prove_properties(design, o, sub_lib, monitors);
          return c;
        };
        // racer_id_base = i: the stall test hook names bmc-first 0 / ind-first 1,
        // exactly as on the two-racer path.
        auto race = fork_race<Cached_run>(1, work, ser_cached, deser_cached, no_sibling,
                                          opts._work_end != livehd::work_clock::time_point{} ? race_deadline_ms(opts) : verify_deadline, i, strategy_units);
        if (!race.forked) {
          return run_strategy(i);  // fork unavailable: in-process (no wall bound), as before
        }
        death[i] = race.death[0];
        if (opts.verify_cache_lookup) {
          for (const auto& k : race.results[0].hits) {
            (void)opts.verify_cache_lookup(k);  // re-count the worker's hit in the parent's tally
          }
        }
        if (opts.verify_cache_store) {
          for (auto& k : race.results[0].stores) {
            opts.verify_cache_store(std::move(k));
          }
        }
        return std::move(race.results[0].r);  // a crashed worker = default result (tagged below)
      };
      // Race both strategies concurrently, as without a cache: running them
      // back to back made every --workdir run wait for bmc-first's full budget
      // even when ind-first settles everything at once. Each finished worker
      // replays its cache hits and stores; a cancelled or killed one ships
      // nothing, so its proofs are only misses next run, never a verdict.
      const std::function<Cached_run(int)> work2 = [&](int i) {
        Cached_run c;
        Lec_options o = opts;
        o.engine = "bmc";
        if (i == 1 && o.bound > kIndFirstBound) {
          o.bound = kIndFirstBound;
        }
        if (i == 1) {
          o.reuse_dir.clear();  // the reuse store is bmc-first's alone (== run_strategy)
        }
        if (opts.verify_cache_lookup) {
          o.verify_cache_lookup = [&c, &opts](std::string_view key) {
            const bool hit = opts.verify_cache_lookup(key);
            if (hit) {
              c.hits.emplace_back(key);
            }
            return hit;
          };
        }
        if (opts.verify_cache_store) {
          o.verify_cache_store = [&c](std::string key) { c.stores.push_back(std::move(key)); };
        }
        c.r = prove_properties(design, o, sub_lib, monitors);
        return c;
      };
      const std::function<bool(int, const Cached_run&)> trust2 = [&](int i, const Cached_run& c) { return trust(i, c.r); };
      auto race2 = fork_race<Cached_run>(2, work2, ser_cached, deser_cached, trust2, verify_deadline);
      if (race2.forked) {
        for (int i = 0; i < 2; ++i) {
          if (opts.verify_cache_lookup) {
            for (const auto& k : race2.results[i].hits) {
              (void)opts.verify_cache_lookup(k);
            }
          }
          if (opts.verify_cache_store) {
            for (auto& k : race2.results[i].stores) {
              opts.verify_cache_store(std::move(k));
            }
          }
        }
        winner = race2.winner;
        A = std::move(race2.results[0].r);
        B = std::move(race2.results[1].r);
        death[0] = race2.death[0];  // why a strategy died (out of memory is TIMEOUT-memory, never a crash)
        death[1] = race2.death[1];
      } else {
        A = run_cached(0);  // bmc-first
        if (trust(0, A)) {
          winner = 0;
        } else {
          B = run_cached(1);  // ind-first
          if (trust(1, B)) {
            winner = 1;
          }
        }
      }
    }
    if (winner >= 0) {
      // Sum BEFORE the move: the loser's strategy really ran (or was cancelled
      // mid-solve) and its cvc5 effort is part of this run's cost.
      Cvc5_stats both = A.cvc5;
      both += B.cvc5;
      Verify_result r = (winner == 0) ? std::move(A) : std::move(B);
      r.detail = "auto verify: " + std::string(winner == 0 ? "bmc-first" : "ind-first") + " settled every obligation definitively"
                 + " (cancelled the other strategy)" + "; " + r.detail;
      r.elapsed_work = now_ms(t0);
      r.cvc5 = both;  // assign: the winner's own stats are already inside `both`
      return r;
    }
    // A crashed child surfaces as the DEFAULT Verify_result (empty detail AND no
    // props); a child that ran but found no obligations carries a non-empty
    // detail ("...no assert/assert_always obligations found"). Distinguish them
    // so an obligation-free design is not misreported as a crash.
    const bool a_ran = !A.detail.empty() || !A.props.empty();
    const bool b_ran = !B.detail.empty() || !B.props.empty();
    if (!a_ran && !b_ran) {
      res.verdict = Verdict::Undecided;
      res.detail
          = "auto verify: both strategies died without a result (bmc-first: " + (death[0].empty() ? std::string{"engine crash, no exit status"} : death[0])
            + "; ind-first: " + (death[1].empty() ? std::string{"engine crash, no exit status"} : death[1]) + ")";
      res.elapsed_work = now_ms(t0);
      // Nothing to merge: neither child produced a blob, so both A.cvc5 and
      // B.cvc5 are the default-constructed empty struct.
      return res;
    }
    // Aggregate verdict recomputed from per-obligation verdicts (same rule as
    // the tail of the single-strategy run, aggregate_verify_verdict): Refuted
    // dominates; anything unresolved -> Undecided; a design with no assert
    // obligation at all (and no open or refuted checked assume) is Proven with
    // nothing_to_check -- REFUTED-vacuous at the top level, never a silent full proof.
    auto recompute_verdict = [](Verify_result& v) { aggregate_verify_verdict(v); };
    if (!a_ran || !b_ran || A.props.size() != B.props.size()) {
      // One strategy crashed (or the wall deadline killed it), or the two
      // disagree on the obligation count (an encode/monitor error hit one at a
      // different point): fall back to the more complete single run rather than
      // misalign obligations by index.
      const bool a_wins = !b_ran || (a_ran && A.props.size() >= B.props.size());
      Verify_result r = a_wins ? A : B;
      // Adopting ind-first ALONE: it ran at the shallow kIndFirstBound, so its
      // bounded-Proven covers only a couple of cycles of the requested bound --
      // adopting it verbatim turned a deep reachable bug (or a bmc-first
      // Unknown) into a PASS. Keep only what ind-first SETTLED (a reachable
      // refute, an unbounded induction proof) and demote every other proof to
      // Unknown, the same "shallow bounded-Proven never masks bmc-first"
      // rule the per-obligation merge below applies.
      int n_demoted = 0;
      // Per-obligation reason: no solver gave up at `undecided_at` (bmc-first has
      // no result; ind-first was never asked past its shallow bound), so the
      // reports must not say "solver gave up at cycle N".
      const std::string why_dead
          = !a_ran ? (!death[0].empty() ? "bmc-first strategy died: " + death[0] : std::string{"bmc-first strategy died (engine crash, no exit status)"})
                   : "bmc-first strategy produced a differing obligation count (a bug: the strategies encode the same design)";
      int min_proven_to = -1;
      if (!a_wins && opts.bound > kIndFirstBound) {
        for (auto& p : r.props) {
          if (p.verdict != Verdict::Proven || p.unbounded || (p.kind == "assume" && is_unchecked_assume_class(p.aclass))) {
            continue;
          }
          p.verdict = Verdict::Undecided;
          if (p.undecided_at < 0) {
            p.undecided_at = p.proven_to + 1;  // first cycle no surviving strategy checked
          }
          p.undecided_why = std::format("proven to cycle {}; not checked past cycle {}: {}", p.proven_to, p.proven_to, why_dead);
          min_proven_to = min_proven_to < 0 ? p.proven_to : std::min(min_proven_to, p.proven_to);
          ++n_demoted;
        }
        recompute_verdict(r);
      }
      r.detail = "auto verify: using " + std::string(a_wins ? "bmc-first" : "ind-first")
                 + " (the other strategy crashed or produced a differing obligation count); "
                 + (n_demoted > 0 ? std::format("{} shallow bounded proof(s) of ind-first (bound={}) demoted to undecided "
                                                "(proven to cycle {} at most; bmc-first produced no result at the requested "
                                                "bound={}: {}); ",
                                                n_demoted, kIndFirstBound, min_proven_to, opts.bound, why_dead)
                                  : std::string{})
                 + r.detail;
      r.elapsed_work = now_ms(t0);
      r.cvc5 = A.cvc5;   // assign then merge: whichever side `r` is, this
      r.cvc5 += B.cvc5;  // rebuilds the pair exactly once (a crashed side is empty)
      return r;
    }
    Verify_result m = A;  // carries checked_steps / reset_hold base; props recomputed below
    m.props.clear();
    // Both strategies solved to completion here, so both cvc5 budgets were spent.
    m.cvc5 = A.cvc5;
    m.cvc5 += B.cvc5;
    int n_ind_unbounded = 0;
    for (size_t i = 0; i < A.props.size(); ++i) {
      const auto& a = A.props[i];
      const auto& b = B.props[i];
      Prop_result chosen;
      if (a.verdict == Verdict::Refuted) {
        chosen = a;  // bmc-first's deep reachable CEX (with the earliest-cycle trace)
      } else if (b.verdict == Verdict::Refuted) {
        chosen = b;
      } else if (a.unbounded) {
        chosen = a;  // proven every cycle of every bound (settles it)
      } else if (b.unbounded) {
        chosen = b;
        ++n_ind_unbounded;
      } else {
        // Neither refuted nor unbounded: take the strategy that explored DEEPER
        // (reach = the deepest cycle it resolved/attempted), so ind-first's
        // shallow bounded-Proven never masks bmc-first's deeper Unknown (a
        // strategy that gave up at a deep cycle carries more information than one
        // that bounded-proved only a couple of cycles). On a tie, prefer the one
        // that actually PROVED its reach over the one that gave up there.
        auto reach = [](const Prop_result& p) { return std::max(p.proven_to, std::max(p.refuted_at, p.undecided_at)); };
        const int ra = reach(a), rb = reach(b);
        if (ra > rb) {
          chosen = a;
        } else if (rb > ra) {
          chosen = b;
        } else {
          // Tie: prefer bmc-first (it ran the requested bound, so its reasons
          // name the user's formal.bound) unless only ind-first proved it.
          chosen = (b.verdict == Verdict::Proven && a.verdict != Verdict::Proven) ? b : a;
        }
      }
      m.props.push_back(std::move(chosen));
    }
    m.checked_steps = std::max(A.checked_steps, B.checked_steps);
    m.reset_hold = std::max(A.reset_hold, B.reset_hold);
    m.max_history = std::max(A.max_history, B.max_history);
    m.reset_detected = A.reset_detected || B.reset_detected;
    m.vacuous = A.vacuous || B.vacuous;
    m.cex_free_box = A.cex_free_box || B.cex_free_box;  // design-wide (cleared below unless Refuted)
    // Structured timeout core: prop indices are walk-stable across the two
    // strategies; keep the richer core but drop entries the merge resolved.
    m.budget_core = A.budget_core.empty() ? B.budget_core : A.budget_core;
    std::erase_if(m.budget_core, [&](int ix) { return ix < 0 || ix >= static_cast<int>(m.props.size()) || m.props[ix].verdict != Verdict::Undecided; });
    // Mined invariants: both strategies mine independently; prefer the deeper
    // bmc-first harvest (its base proof covers more cycles), else ind-first's.
    m.mined = !A.mined.empty() ? A.mined : B.mined;
    recompute_verdict(m);
    m.detail = "auto verify: " + std::string(cache_active ? "ran" : "raced") + " bmc-first(bound=" + std::to_string(A.checked_steps)
               + ") | ind-first(bound=" + std::to_string(B.checked_steps) + "), " + std::to_string(n_ind_unbounded)
               + " obligation(s) proven unbounded by induction-first; bmc-first: " + A.detail + " || ind-first: " + B.detail;
    m.unsupported = A.unsupported || B.unsupported;  // shared encoder
    aggregate_verify_verdict(m);                     // re-run with the merged unsupported flag
    m.elapsed_work = now_ms(t0);
    return m;
  }

  if (opts.engine != "bmc") {
    res.detail += "; engine '" + opts.engine + "' not supported for verify (bmc only): the selected engine cannot check this "
                  "functionality";
    return res;
  }

  // `full` = the obligations must hold BOTH during reset and free-running:
  // run the two windows as independent sub-queries and merge per property
  // (walk order is deterministic, so props line up by index).
  if (opts.phase == "full") {
    Lec_options o1 = opts;
    o1.phase = "just_reset";
    Lec_options o2 = opts;
    o2.phase = "after_reset";
    Verify_result r1 = prove_properties(design, o1, sub_lib, monitors);
    Verify_result r2 = prove_properties(design, o2, sub_lib, monitors);
    Verify_result m = std::move(r2);  // after_reset is the primary view
    m.cvc5 += r1.cvc5;                // both windows built their own solver; both count
    m.detail = "full: just_reset AND after_reset; " + m.detail + " | just_reset: " + r1.detail;
    if (m.props.size() == r1.props.size()) {
      for (size_t i = 0; i < m.props.size(); ++i) {
        auto& a = m.props[i];
        const auto& b = r1.props[i];
        if (b.verdict == Verdict::Refuted && a.verdict != Verdict::Refuted) {
          a = b;  // a during-reset violation dominates
        } else if (b.verdict == Verdict::Undecided && a.verdict == Verdict::Proven && (a.kind != "assume" || !is_unchecked_assume_class(a.aclass))) {
          a.verdict = Verdict::Undecided;
          a.undecided_at = b.undecided_at;
          a.undecided_why = b.undecided_why;
        }
      }
    }
    m.vacuous = m.vacuous || r1.vacuous;
    m.unsupported = m.unsupported || r1.unsupported;
    m.cex_free_box = m.cex_free_box || r1.cex_free_box;
    const bool nothing_either = m.nothing_to_check && r1.nothing_to_check;
    if (r1.verdict == Verdict::Refuted || m.verdict == Verdict::Refuted) {
      m.verdict = Verdict::Refuted;
    } else if (r1.verdict == Verdict::Undecided || m.verdict == Verdict::Undecided) {
      m.verdict = Verdict::Undecided;
    }
    m.nothing_to_check = nothing_either && m.verdict == Verdict::Proven;
    if (m.verdict != Verdict::Refuted) {
      m.cex_free_box = false;
    }
    m.elapsed_work = now_ms(t0);
    return m;
  }

  // cvc5 solve-insight instrumentation (lhd.stats). The DECLARATION ORDER is
  // mandatory and load-bearing -- probe BEFORE the Solver (the plugin must
  // outlive it), attach() BEFORE any assertFormula/push (cvc5 throws otherwise),
  // Stats_guard AFTER the Solver (its dtor snapshots getStatistics() and must run
  // while the solver is alive). See the twin in prove_equal_impl. Null `acc` ==
  // no-op, so nothing is paid when stats are off.
  cvc5::TermManager tm;
  Solve_probe probe(tm, acc);
  cvc5::Solver solver(tm);
  probe.attach(solver);
  Stats_guard stats_guard(solver, probe, acc);
  // Every check on this incremental solver (and on the private iso/gso ones
  // below) charges its cvc5 resource units to the deterministic work clock.
  Solver_work_meter solver_meter(solver);
  int64_t side_charged = 0;  // the iso / gso side solver's mark
  const auto charge_side = [&](cvc5::Solver& s) {
    if (&s == &solver) {
      solver_meter.charge();
    } else {
      charge_solver_work(s, side_charged);
    }
  };
  // Keep the same per-entry symbols for the whole unroll, induction and
  // guard checks. Even a four-entry bank otherwise forces the array solver
  // to compare symbolic addresses across every pair of cycles. Mining needs
  // the original terms to relate learned literals back to state symbols.
  bool has_mem = false;
  bool small_only = expand_arrays && opts.spec_mining_work == 0;
  auto inspect_memories = [&](hhds::Graph* graph) {
    for (auto node : graph->occurrences().nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) == Ntype_op::Memory) {
        has_mem = true;
        const auto sig = read_mem_sig(node);
        if (sig.addr_w <= 0 || static_cast<uint32_t>(sig.addr_w) > kArray_blast_index_bits) {
          small_only = false;
          break;
        }
      }
    }
  };
  inspect_memories(design);
  if (monitors) {
    for (const auto& monitor : *monitors) {
      if (monitor.graph) {
        inspect_memories(monitor.graph);
      }
    }
  }
  std::optional<Array_blaster> arrays;
  if (has_mem && small_only) {
    arrays.emplace(tm);
    has_mem = false;
  }
  auto solver_term = [&](const cvc5::Term& t) {
    if (!arrays) {
      return t;
    }
    auto rewritten = arrays->rewrite(t);
    if (arrays->failed() || arrays->saw_large_array()) {
      throw Use_array_theory{};
    }
    return rewritten;
  };
  auto check_bad = [&](cvc5::Solver& s, const cvc5::Term& bad, const cvc5::Term& act) {
    const auto term = solver_term(bad);
    return act.isNull() ? s.checkSatAssuming(term) : s.checkSatAssuming({term, act});
  };
  solver.setLogic(has_mem ? "QF_ABV" : "QF_BV");
  if (opts.work_budget > 0) {
    solver.setOption("reproducible-resource-limit", rlimit_of_ticks(static_cast<long long>(opts.work_budget) * 1000));
  }
  // Deterministic per-obligation budget (compile tier): machine- and
  // build-mode-independent, so an elided runtime check is reproducible. rlimit-per
  // resets per checkSatAssuming, so each obligation gets the same budget.
  if (opts.compile_resource_limit > 0) {
    solver.setOption("reproducible-resource-limit", std::to_string(opts.compile_resource_limit));
  }
  // Same solver-config rules as prove_equal: the eager internal bit-blaster is
  // the trustworthy config (the lazy default has a spurious-SAT history) but has
  // no array theory, so memory designs keep the default solver.
  // Verify uses EAGER bit-blasting to CaDiCaL: the whole problem is bit-blasted
  // once, with no lazy theory layer (the spurious-SAT history was the LAZY
  // mode). ~100x faster than bitblast-internal on the multiplier benchmark, with
  // identical verdicts. LHD_VERIFY_BV_SOLVER (local experiment only) overrides it.
  if (!has_mem) {
    const char* bvs = livehd::debug::env<"LHD_VERIFY_BV_SOLVER">();
    if (bvs != nullptr && *bvs != '\0') {
      solver.setOption("bv-solver", bvs);
    } else {
      solver.setOption("bv-solver", "bitblast");
      solver.setOption("bitblast", "eager");
      solver.setOption("bv-sat-solver", "cadical");
    }
  }
  // LHD_VERIFY_CVC5_OPTS="name=value;name=value" (local experiment only).
  if (const char* xo = livehd::debug::env<"LHD_VERIFY_CVC5_OPTS">(); xo != nullptr) {
    std::string_view rest{xo};
    while (!rest.empty()) {
      auto semi = rest.find(';');
      auto item = rest.substr(0, semi);
      if (auto eq = item.find('='); eq != std::string_view::npos) {
        solver.setOption(std::string{item.substr(0, eq)}, std::string{item.substr(eq + 1)});
      }
      rest = semi == std::string_view::npos ? std::string_view{} : rest.substr(semi + 1);
    }
  }
  configure_solver(solver, solver_profile("verify"), {.has_mem = has_mem, .witness = opts.witness, .compiler_budget = opts.compile_resource_limit > 0});
  if (opts.witness) {
    solver.setOption("produce-models", "true");
  }
  // Timeout-core diagnosis (formal.spec_mining_work): unsat-core production
  // AND the timeout-core budget must be armed at setup — both are rejected once
  // the solver is "fully initialized" (after the first checkSat). Opt-in only
  // (default 0), so a normal run pays nothing. The same gate arms the P3 mining
  // inputs: learned-literal production (candidate source 1) and models (the
  // template seed sample) — all experimental cvc5 surface, guarded at use.
  if (opts.spec_mining_work > 0) {
    solver.setOption("produce-unsat-cores", "true");
    solver.setOption("timeout-core-timeout", std::to_string(static_cast<long long>(opts.spec_mining_work) * 1000));
    if (!opts.ignore_assumes) {
      solver.setOption("produce-learned-literals", "true");
      solver.setOption("produce-models", "true");
    }
  }

  // ── Total solver-time budget (on iff timeout>0 && rlimit==0) ───
  // Mirror the hierarchical lec scheduler at OBLIGATION granularity: bound the
  // whole prove_properties run to ~opts.work_budget of cvc5 time across every
  // obligation-check and cycle, instead of opts.work_budget PER checkSatAssuming (the
  // D×T hazard — O obligations × C cycles each getting the full budget). SOUND:
  // it only ever yields Unknown or a shallower bounded proof, never a false
  // Proven/Refuted. OFF for the deterministic rlimit / compile tier (rlimit>0 or
  // timeout==0) so those stay machine-reproducible. engine=auto races two whole-
  // run strategies, each its own prove_properties call, so each self-bounds to
  // `timeout` (fork children can't share this in-process accumulator — that is
  // fine: two strategies budgeted to T apiece is the intended parallelism).
  const bool solve_budget_on = opts.work_budget > 0 && opts.compile_resource_limit == 0;
  const long long solve_budget_ms = static_cast<long long>(opts.work_budget) * 1000;
  // The floor every unsettled obligation is guaranteed once the total is spent
  // (the per-unit min_work). Clamped to >=1ms because 0 reads as UNBOUNDED to cvc5,
  // which would turn the floor into "no limit at all" — the exact opposite.
  const long long min_ms = std::max<long long>(1, static_cast<long long>(opts.min_work) * 1000);
  long long solve_spent_ms = 0;
  bool budget_capped = false;  // an obligation was frozen for lack of budget
  // Prop indices the total-budget freeze stopped deepening: each is cut before
  // the requested last cycle, which is TIMEOUT-budget (not a smaller bounded
  // proof) unless induction later proves it unbounded.
  absl::flat_hash_set<size_t> budget_frozen;
  // Wall time of each obligation's latest solver check (prop index -> ms). The
  // freeze below spares a checked ASSUME whose checks are CHEAP: it does not
  // re-burn the floor, and it is a premise (prove-then-use) -- freezing it left
  // a mined assume that proves in milliseconds per cycle "proven to cycle 2" of
  // 4, TIMEOUT-budget and unused at the deeper cycles, only because a hard
  // sibling assert had spent the total. Asserts keep the freeze.
  absl::flat_hash_map<size_t, long long> last_check_ms;
  const long long cheap_check_ms = std::max<long long>(1, min_ms / 10);
  // Obligations that ran on the floor. A SET of prop indices, not a counter of
  // checks: one obligation is checked once per BMC cycle, so counting checks
  // reported "5 floored" on a 4-obligation design — the report promises UNITS.
  absl::flat_hash_set<size_t> floored_units;
  bool last_check_floored = false;  // set by budget_check, read at the obligation site
  auto budget_spent = [&]() { return solve_budget_on && solve_spent_ms >= solve_budget_ms; };
  // Budget-aware checkSatAssuming: while budget remains it shrinks tlimit-per to
  // the remaining budget; once spent it FLOORS each attempt at 1s so a straggler
  // still earns a real verdict (matching the hier-lec scheduler) instead of a
  // silent skip. The FREEZE of already-bounded obligations (below) is what bounds
  // the total — this only ensures no single obligation-check runs unbounded.
  // No-op accounting when the budget is off.
  // Per-scope assume ACTIVATION literals (formal blocks are independent
  // tests). Each formal block gets one fresh Boolean constant;
  // the block's free assumes are asserted as `act => holds` instead of `holds`,
  // and an obligation belonging to that block is checked with its own `act`
  // added to the checkSatAssuming set. A sibling block's `act` stays FREE, so
  // the solver satisfies its implications by picking act=false and the sibling's
  // assumes constrain nothing. Design-tier assumes carry no literal and so are
  // in force everywhere, which is exactly the two-tier intent already recorded
  // for the compile gate. One encode, no push/pop, no re-solve per block.
  absl::flat_hash_map<std::string, cvc5::Term> scope_act;
  if (monitors != nullptr) {
    for (const auto& m : *monitors) {
      if (m.scope.empty() || scope_act.count(m.scope) != 0) {
        continue;
      }
      scope_act.emplace(m.scope, tm.mkConst(tm.getBooleanSort(), "act_scope:" + m.scope));
    }
  }
  // The activation literal governing `scope`, or a null Term for the design tier
  // (and for any scope with no literal — an unscoped monitor stays design-tier).
  auto act_of = [&](const std::string& scope) -> cvc5::Term {
    if (scope.empty()) {
      return cvc5::Term();
    }
    auto it = scope_act.find(scope);
    return it == scope_act.end() ? cvc5::Term() : it->second;
  };
  // A closed unit of a contract runs on free inputs beside its callers
  // (`__ct_unit`, inou/prp/prp2lnast_goals.cpp): nothing outside it bears on its
  // goals, nor its assumes on theirs. So each one is a scope, and so are the
  // callers -- unless a formal block needs their assumes in force.
  auto unit_scope = [&](const Encoded& eo, const std::string& instance) -> std::string {
    constexpr std::string_view k_unit = "__ct_unit";
    std::string scope;
    if (const auto at = instance.rfind(k_unit); at != std::string::npos) {
      scope = std::string(k_unit_scope) + instance.substr(0, at + k_unit.size());
    } else if ((monitors == nullptr || monitors->empty())
               && std::any_of(eo.prop_instance.begin(), eo.prop_instance.end(), [&](const auto& p) { return p.second.contains(k_unit); })) {
      scope = k_unit_scope;
    }
    if (!scope.empty() && !scope_act.contains(scope)) {
      scope_act.emplace(scope, tm.mkConst(tm.getBooleanSort(), "act_scope:" + scope));
    }
    return scope;
  };
  auto budget_check = [&](const cvc5::Term& bad, const cvc5::Term& act = cvc5::Term()) -> cvc5::Result {
    if (acc != nullptr) {  // --stats: LiveHD counts checks itself (cvc5 exposes none)
      ++acc->checks;
    }
    if (solve_budget_on) {
      const long long remaining = solve_budget_ms - solve_spent_ms;
      last_check_floored = remaining < min_ms;  // this check runs past the soft total, on the floor
      solver.setOption("reproducible-resource-limit", rlimit_of_ticks(std::max<long long>(min_ms, remaining)));
    }
    const auto tq = livehd::work_clock::now();
    cvc5::Result r = check_bad(solver, bad, act);
    solver_meter.charge();
    if (solve_budget_on) {
      solve_spent_ms += now_ms(tq);
    }
    return r;
  };
  // Timeout-core diagnosis (formal.spec_mining_work): each obligation left Unknown
  // remembers the `bad` term of its stuck cycle, so a post-run getTimeoutCore
  // can name the toxic subset. prop index -> its last violated-condition term.
  absl::flat_hash_map<size_t, cvc5::Term> unknown_bad;

  std::vector<cvc5::Term> asserted;
  auto assert_formula = [&](const cvc5::Term& t) {
    solver.assertFormula(solver_term(t));
    asserted.push_back(t);
  };
  // Assert a fact that is only valid inside `scope`: design tier -> plain, a
  // formal block -> `act => t`, so it is inert while any other block's
  // obligations are being discharged. Used for BOTH a block's free (env)
  // assumes and the frontier facts its proven obligations contribute — a fact
  // entailed under block B's assumes is only sound under block B.
  auto assert_scoped = [&](const std::string& scope, const cvc5::Term& t) {
    cvc5::Term act = act_of(scope);
    assert_formula(act.isNull() ? t : tm.mkTerm(cvc5::Kind::IMPLIES, {act, t}));
  };

  // Blackbox presence: a Sub with no body that sub_lib cannot flatten becomes
  // free per-cycle output symbols — an over-approximation. Proven stays sound
  // (holds for ALL box behaviors); a Refuted may be an artifact of the free box,
  // so it is downgraded to Unknown below (the single-design analog of
  // prove_equal's incomplete-correspondence gate).
  bool has_bbox = false;
  for (auto node : design->grouped_hierarchy().nodes()) {  // OR-reduction into has_bbox: order-free
    if (graph_util::type_op_of(node) != Ntype_op::Sub || node.get_subnode_graph() != nullptr) {
      continue;
    }
    // Property primitives are not real boxes -- also when a loaded `lg:` lost
    // the body-less primitive's binding (is_property_marker reads the name).
    if (graph_util::is_property_marker(node)) {
      continue;
    }
    bool flattenable = false;
    if (sub_lib != nullptr) {
      if (auto git = sub_lib->find(node.get_subnode_gid()); git != sub_lib->end() && git->second != nullptr) {
        flattenable = true;
        for (auto dn : git->second->body().nodes(hhds::Node_order::forward)) {
          auto dop = graph_util::type_op_of(dn);
          if (dop == Ntype_op::Flop || dop == Ntype_op::Fflop || dop == Ntype_op::Latch || dop == Ntype_op::Memory) {
            flattenable = false;
            break;
          }
        }
      }
    }
    if (!flattenable) {
      has_bbox = true;
      break;
    }
  }

  Encoder enc(tm);
  enc.set_sub_lib(sub_lib);
  enc.set_emit_props(true);
  // Submodule port taps: a monitor may bind a SUBMODULE port (Src::output with
  // a "\x05tap:<inst>.<port>" key); tell the encoder which instances to tap.
  // The set outlives every encode (probe / per-cycle loop / induction frames).
  absl::flat_hash_set<std::string> tap_insts;
  for (size_t mi = 0; monitors != nullptr && mi < monitors->size(); ++mi) {
    for (const auto& b : (*monitors)[mi].binds) {
      constexpr std::string_view pfx{"\x05tap:", 5};
      if (b.src == Monitor::Bind::Src::output && std::string_view(b.key).substr(0, pfx.size()) == pfx) {
        auto rest = std::string_view(b.key).substr(pfx.size());
        if (auto dot = rest.rfind('.'); dot != std::string_view::npos) {
          tap_insts.insert(std::string(rest.substr(0, dot)));
        }
      }
    }
  }
  if (!tap_insts.empty()) {
    enc.set_port_taps(&tap_insts);
  }

  // Primary inputs (one design).
  struct In {
    int w;
    bool sgn;
    std::optional<std::pair<int64_t, int64_t>> range = {};
  };
  absl::flat_hash_map<std::string, std::pair<int64_t, int64_t>> ranged_ports;  // inputs held to their declared range
  Io_name_map<In> ins;
  {
    auto gio = design->get_io();
    for (const auto& d : gio->get_input_pin_decls()) {
      auto pin = design->get_input_pin(d.name);
      int w = gu::real_width(pin, *gio, d.name);
      if (w == 0) {
        w = 1;
      }
      bool sgn = pin.is_invalid() ? !gio->is_unsign(d.name) : !graph_util::is_unsign(pin);
      ins[d.name] = In{w, sgn, opts.hold_input_ranges ? declared_input_range(pin) : std::nullopt};
      if (const auto& range = ins[d.name].range; range) {
        ranged_ports.emplace(std::string(d.name), *range);
      }
    }
  }

  auto reset_negset = detect_resets(opts, ins, {design});
  const bool phase_reset = opts.phase == "just_reset";
  const bool phase_run = opts.phase == "after_reset";

  // Reset-hold prologue: reset_cycles extended to the pipeline flush latency
  // (same MAX-parallel / SUM-series flop-weighted metric as prove_equal).
  int reset_hold = phase_run ? (opts.reset_cycles > 0 ? opts.reset_cycles : 1) : 0;
  if (phase_run) {
    int flush = pipeline_flush_latency(design);
    if (flush > reset_hold) {
      reset_hold = flush;
    }
  }
  const int N = opts.bound > 0 ? opts.bound : 6;
  const int total_cyc = N + reset_hold;
  res.checked_steps = N;
  res.reset_hold = reset_hold;
  // A reset prologue actually pinned state[0] iff a primary reset input was
  // found (structural reset_pin, canonical reset name, or an explicit formal.reset).
  // When empty, the after_reset flops start FREE, so a BMC refute may rest on an
  // unreachable initial state — the compile tier gates its hard error on this.
  res.reset_detected = !reset_negset.empty();

  // P3 mining bookkeeping (spec_mining_work>0 only): every per-cycle STATE symbol is
  // remembered with its flop key + cycle so learned literals map back to named
  // signals, and the state map of every cycle is retained so a candidate can be
  // base-proven at each checked cycle by substitution. Zero cost when off.
  const bool mining_on = opts.spec_mining_work > 0 && !opts.ignore_assumes;
  absl::flat_hash_map<uint64_t, std::string> sym2key;
  absl::flat_hash_map<uint64_t, int> sym2cyc;
  std::vector<Io_name_map<Val>> cyc_state;

  // state[0]: reset init (just_reset / free_toreset) or fresh symbols with a
  // driven reset prologue (after_reset); reset-less register-file banks HOLD
  // across the prologue (same rule + rationale as prove_equal).
  Io_name_map<Val> state;
  absl::flat_hash_set<std::string> bank_hold_keys;
  {
    Io_name_map<int> fw;
    Io_name_map<bool> fsgn;
    Io_name_map<Val> init;
    for (auto node : design->occurrences().nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) != Ntype_op::Flop) {
        continue;
      }
      auto q = node.get_driver_pin(0);
      if (q.is_invalid()) {
        continue;
      }
      auto key = canon_flop_name(node.get_hier_name());
      int w = gu::real_width(q);
      if (w == 0) {
        w = 1;
      }
      if (auto it = fw.find(key); it == fw.end() || w > it->second) {
        fw[key] = w;
        fsgn[key] = !graph_util::is_unsign(q);
      }
      if (!init.count(key)) {
        if (auto iv = flop_initial(tm, node, w)) {
          init[key] = *iv;
        }
      }
    }
    for (const auto& [key, w] : fw) {
      if ((!phase_run || livehd::graph_util::is_single_edge_phase_key(key)) && init.count(key)) {
        state[key] = init.at(key);
      } else {
        state[key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(w)), "s0_" + key), w, fsgn.at(key)};
      }
      if (mining_on && state.at(key).term.getKind() == cvc5::Kind::CONSTANT) {
        sym2key[state.at(key).term.getId()] = key;
        sym2cyc[state.at(key).term.getId()] = 0;
      }
    }
    for (const auto& [key, w] : fw) {
      if (init.count(key)) {
        continue;
      }
      auto us = key.rfind('_');
      if (us == std::string::npos || us + 1 >= key.size()) {
        continue;
      }
      std::string idx = key.substr(us + 1);
      if (idx.empty() || !std::all_of(idx.begin(), idx.end(), [](unsigned char c) { return std::isdigit(c); })) {
        continue;
      }
      std::string base = key.substr(0, us);
      int n = 0;
      for (const auto& [k2, w2] : fw) {
        if (k2.rfind(base + "_", 0) == 0 && !init.count(k2)) {
          auto t = k2.substr(base.size() + 1);
          if (!t.empty() && std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); })) {
            ++n;
          }
        }
      }
      if (n > 1) {
        bank_hold_keys.insert(key);
      }
    }
  }

  // Memory state[0]: fresh array per cut key.
  Io_name_map<cvc5::Term> mem;
  {
    Io_name_map<int> occ;
    for (auto node : design->body().nodes(hhds::Node_order::forward)) {
      if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
        continue;
      }
      Mem_sig sig = read_mem_sig(node);
      if (sig.bits <= 0 || sig.size <= 0) {
        continue;
      }
      std::string sg = std::to_string(sig.size) + "x" + std::to_string(sig.bits);
      std::string key = mem_state_key(sig, occ[sg]++);
      if (mem.count(key)) {
        continue;
      }
      cvc5::Sort asort = tm.mkArraySort(tm.mkBitVectorSort(static_cast<uint32_t>(sig.addr_w)), tm.mkBitVectorSort(static_cast<uint32_t>(sig.bits)));
      mem[key] = tm.mkConst(asort, "m0_" + key);
    }
  }
  // The state before cycle 0, for the start of a counterexample's trace.
  const Io_name_map<Val> start_state = state;
  const Io_name_map<cvc5::Term> start_mem = mem;
  Io_name_map<std::string> start_name;  // memory key -> name, filled at the first trace
  Io_name_map<Mem_sig> start_sig;       // memory key -> shape, likewise
  Io_name_map<cvc5::Term> mem0;         // memory key -> its contents in cycle 0, from the encoder

  // ── P1 assume classification: input | internal | unchecked ────────────────
  // One PROBE encode against FRESH state/memory symbols classifies every
  // assume-kind obligation STRUCTURALLY before any cycle is asserted: a cond
  // whose transitive support (expanded through the probe's defining equalities)
  // reaches a state or memory symbol is INTERNAL; a cond over primary inputs
  // only (free blackbox outputs count as inputs) is INPUT. Child input and
  // local/state assumptions -- and a selected-top input one, too -- are proof
  // obligations under the prove-then-use discipline: asserting an unproven
  // claim could fake a PROVEN. Only `assume_nocheck` and
  // formal.assume_check=false keep constraints active without checks.
  // The class label drives both solver policy and diagnostics: a refuted child
  // INPUT assume earns the "spell it assume_nocheck" hint, while an INTERNAL one
  // is a real design claim gone wrong.
  // Only a monitor statement listed in Monitor::nocheck_lines is exempt —
  // UNCHECKED by explicit user fiat.
  // Nothing from the probe is asserted into the solver; the extra encode is
  // skipped when no assume exists and for the compile tier (ignore_assumes).
  absl::flat_hash_map<int, std::string> occ_aclass;  // occ_key -> input|internal|unchecked
  {
    auto graph_has_assume = [](hhds::Graph* gg) {
      // fast_hier: an existence scan. Being lazy, the early return below now
      // actually stops the walk -- forward_hier materialized+sorted the entire
      // design before yielding the first node, so the `return true` saved nothing.
      for (auto node : gg->grouped_hierarchy().nodes()) {
        if (graph_util::type_op_of(node) != Ntype_op::Sub) {
          continue;
        }
        auto sio = node.get_subnode_io();
        if (sio == nullptr || sio->get_name() != graph_util::fproperty_module_name) {
          continue;
        }
        if (std::string_view nm = graph_util::node_name_of(node); nm.rfind("assume\x1f", 0) == 0 || nm.rfind("assume_nocheck\x1f", 0) == 0) {
          return true;
        }
      }
      return false;
    };
    bool want_probe = !opts.ignore_assumes && graph_has_assume(design);
    for (size_t mi = 0; !want_probe && monitors != nullptr && mi < monitors->size(); ++mi) {
      want_probe = (*monitors)[mi].graph != nullptr && graph_has_assume((*monitors)[mi].graph);
    }
    if (want_probe) {
      Io_name_map<Val> psh;
      for (const auto& [name, info] : ins) {
        psh[name]
            = Val{hold_declared_range(tm, tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(info.w)), "pin_" + name), info.w, info.range), info.w, info.sgn};
      }
      Io_name_map<Val> pstate;
      for (const auto& [key, v] : state) {
        pstate[key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "pst_" + key), v.width, v.is_signed};
      }
      Io_name_map<cvc5::Term> pmem;
      for (const auto& [key, a] : mem) {
        pmem[key] = tm.mkConst(a.getSort(), "pm_" + key);
      }
      absl::flat_hash_set<uint64_t> targets;  // the state/memory symbol ids
      for (const auto& [key, v] : pstate) {
        targets.insert(v.term.getId());
        psh[key] = v;
      }
      for (const auto& [key, a] : pmem) {
        targets.insert(a.getId());
      }
      Io_name_map<Val> preads;
      Encoded pe = enc.encode(design, &psh, "p_", &pmem, &preads);
      // Defining equalities (lhs symbol -> rhs term): the encoder introduces
      // intermediate symbols whose cones live on the rhs, so the support walk
      // must expand through them or a state dependency hides behind a temp.
      absl::flat_hash_map<uint64_t, cvc5::Term> defs;
      auto add_defs = [&defs](const Encoded& eo) {
        for (const auto& [l, r] : eo.equalities) {
          defs.emplace(l.getId(), r);
        }
      };
      auto cond_reaches = [&](const cvc5::Term& root, const absl::flat_hash_set<uint64_t>& sought) {
        absl::flat_hash_set<uint64_t> seen;
        std::vector<cvc5::Term> stk{root};
        while (!stk.empty()) {
          cvc5::Term t = stk.back();
          stk.pop_back();
          if (!seen.insert(t.getId()).second) {
            continue;
          }
          if (sought.contains(t.getId())) {
            return true;
          }
          if (auto it = defs.find(t.getId()); it != defs.end()) {
            stk.push_back(it->second);
          }
          for (const auto& c : t) {
            stk.push_back(c);
          }
        }
        return false;
      };
      auto classify = [&](const Encoded& eo, int occ_base, const Monitor* mon) {
        for (const auto& [name, v] : eo.outputs) {
          auto k = parse_prop_key(name);
          if (!k || !is_assume_kind(k->kind)) {
            continue;
          }
          std::string cls;
          if (!opts.assume_check) {
            cls = "check_disabled";
          } else if (k->kind == "assume_nocheck") {
            cls = "unchecked";
          } else if (mon != nullptr && !mon->nocheck_lines.empty()) {
            if (auto colon = k->loc.rfind(':'); colon != std::string::npos && mon->nocheck_lines.contains(std::atoi(k->loc.c_str() + colon + 1))) {
              cls = "unchecked";
            }
          }
          if (cls.empty()) {
            // A plain assume is an obligation wherever it is written (docs
            // 05-assert): a selected-top IO one included, although no parent can
            // establish it -- over free inputs it refutes unless it is a
            // tautology, and the refute hints at assume_nocheck.
            cls = cond_reaches(v.term, targets) ? "internal" : "input";
          }
          occ_aclass[occ_base + k->occ] = cls;
        }
      };
      if (pe.ok) {  // probe-encode failure: occ_aclass stays empty -> assumes
                    // default to "internal" (sound), and the main loop's own
                    // encode will fail the run the same way anyway.
        add_defs(pe);
        classify(pe, 0, nullptr);
        for (size_t mi = 0; monitors != nullptr && mi < monitors->size(); ++mi) {
          const Monitor& mon = (*monitors)[mi];
          if (mon.graph == nullptr || !graph_has_assume(mon.graph)) {
            continue;
          }
          Io_name_map<Val> msh;
          bool ok = true;
          for (const auto& b : mon.binds) {
            const Val* v = nullptr;
            if (b.src == Monitor::Bind::Src::input) {
              if (auto it = psh.find(b.key); it != psh.end()) {
                v = &it->second;
              }
            } else if (b.src == Monitor::Bind::Src::state) {
              if (auto it = pstate.find(b.key); it != pstate.end()) {
                v = &it->second;
              }
            } else {
              if (auto it = pe.outputs.find(b.key); it != pe.outputs.end()) {
                v = &it->second;
              }
            }
            if (v == nullptr) {
              ok = false;  // unclassified -> "internal" default at discovery (sound)
              break;
            }
            msh[b.ident] = *v;
          }
          if (!ok) {
            continue;
          }
          Encoded me = enc.encode(mon.graph, &msh, "pm" + std::to_string(mi) + "_", nullptr, nullptr);
          if (!me.ok) {
            continue;
          }
          add_defs(me);
          classify(me, static_cast<int>((mi + 1) * 100000), &mon);
        }
      }
    }
  }
  Io_name_map<Val> reads;

  // Per-cycle input symbols for the witness trace.
  struct Wit_in {
    int cyc;
    std::string name;
    cvc5::Term t;
  };
  std::vector<Wit_in> wit_ins;
  // Debug (LHD_WITNESS_DUMP=<file>): on a cvc5 refute, every input and every
  // register value of the trace, per cycle, for replay on the ABC model.
  const char* wdump = livehd::debug::env<"LHD_WITNESS_DUMP">();
  std::vector<Io_name_map<Val>> dbg_state;
  // Structured trace up to (and including) the violating cycle — model values
  // are only valid right after the SAT checkSatAssuming, so extract eagerly.
  auto build_input_trace = [&](int up_to_cyc) -> Witness_trace {
    Witness_trace tr;
    if (!opts.witness) {
      return tr;
    }
    tr.reset_cycles = phase_run ? reset_hold : 0;
    tr.diverge_cycle = up_to_cyc;
    tr.cycles.resize(static_cast<size_t>(up_to_cyc) + 1);
    for (int c = 0; c <= up_to_cyc; ++c) {
      tr.cycles[static_cast<size_t>(c)].reset_asserted = phase_reset || (phase_run && c < reset_hold);
    }
    for (const auto& wi : wit_ins) {
      if (wi.cyc > up_to_cyc) {
        continue;
      }
      cvc5::Term v = solver.getValue(solver_term(wi.t));
      if (v.isNull()) {
        continue;
      }
      int w = static_cast<int>(v.getSort().getBitVectorSize());
      tr.cycles[static_cast<size_t>(wi.cyc)].inputs.push_back(Witness_in{wi.name, v.getBitVectorValue(10), w});
    }
    for (auto& cy : tr.cycles) {
      std::sort(cy.inputs.begin(), cy.inputs.end(), [](const Witness_in& a, const Witness_in& b) { return a.name < b.name; });
    }
    // The start state: what the solver chose for every register and array.
    // Best effort: a value the solver cannot give leaves that start open.
    tr.start_known = true;
    // Each array's name, by the key the encoder gives it: the same walk
    // (every occurrence, forward), the same shape ordinals. Built at the first trace.
    if ((!start_mem.empty() || !mem0.empty()) && start_name.empty()) {
      Io_name_map<int> occ;
      for (auto node : design->occurrences().nodes(hhds::Node_order::forward)) {
        if (graph_util::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
          continue;
        }
        const Mem_sig sig = read_mem_sig(node);
        if (sig.bits <= 0 || sig.size <= 0) {
          continue;
        }
        const auto key = mem_state_key(sig, occ[std::to_string(sig.size) + "x" + std::to_string(sig.bits)]++);
        start_name.try_emplace(key, canon_flop_name(node.get_hier_name()));
        start_sig.try_emplace(key, sig);
      }
    }
    for (const auto& [key, val] : start_state) {
      try {
        if (cvc5::Term v = solver.getValue(solver_term(val.term)); !v.isNull() && v.getSort().isBitVector()) {
          tr.start_regs.push_back(Witness_in{key, v.getBitVectorValue(10), static_cast<int>(v.getSort().getBitVectorSize())});
        }
      } catch (const cvc5::CVC5ApiException&) {
      }
    }
    std::sort(tr.start_regs.begin(), tr.start_regs.end(), [](const Witness_in& a, const Witness_in& b) { return a.name < b.name; });
    for (const auto& [key, term] : mem0.empty() ? start_mem : mem0) {
      const auto shape = start_sig.find(key);
      if (shape == start_sig.end() || term.isNull() || !term.getSort().isArray()) {
        continue;
      }
      const auto nm = start_name.find(key);
      Witness_trace::Array_start a{.key = key, .name = nm == start_name.end() ? std::string{} : nm->second, .addr_w = shape->second.addr_w, .bits = shape->second.bits, .size = shape->second.size, .fill = "0", .entries = {}};
      try {
        if (arrays) {
          // Blasted to bit-vectors: read each entry through a select.
          if (a.size > 4096) {
            continue;
          }
          const auto iw = term.getSort().getArrayIndexSort().getBitVectorSize();
          for (int i = 0; i < a.size; ++i) {
            const auto sel = tm.mkTerm(cvc5::Kind::SELECT, {term, tm.mkBitVector(iw, static_cast<uint64_t>(i))});
            const auto e = solver.getValue(solver_term(sel)).getBitVectorValue(10);
            if (e != "0") {
              a.entries.emplace_back(std::to_string(i), e);
            }
          }
        } else {
          // An array value is stores over a constant array; the outer store wins.
          cvc5::Term v = solver.getValue(term);
          std::map<std::string, std::string> seen;
          std::vector<std::pair<uint64_t, std::string>> at;
          while (v.getKind() == cvc5::Kind::STORE && v.getNumChildren() == 3) {
            const auto ix = v[1].getBitVectorValue(10);
            if (seen.emplace(ix, v[2].getBitVectorValue(10)).second) {
              at.emplace_back(std::stoull(ix), ix);
            }
            v = v[0];
          }
          if (v.getKind() != cvc5::Kind::CONST_ARRAY) {
            continue;  // not a value this reader knows: the start of the array stays open
          }
          a.fill = v.getConstArrayBase().getBitVectorValue(10);
          std::sort(at.begin(), at.end());
          for (const auto& [n, ix] : at) {
            if (n < static_cast<uint64_t>(a.size) && seen.at(ix) != a.fill) {
              a.entries.emplace_back(ix, seen.at(ix));
            }
          }
        }
        tr.start_arrays.push_back(std::move(a));
      } catch (const cvc5::CVC5ApiException&) {
      }
    }
    std::sort(tr.start_arrays.begin(), tr.start_arrays.end(),
              [](const Witness_trace::Array_start& x, const Witness_trace::Array_start& y) { return x.key < y.key; });
    return tr;
  };
  auto witness_string = [&](const Witness_trace& tr) -> std::string {
    std::string out;
    for (size_t c = 0; c < tr.cycles.size(); ++c) {
      std::vector<std::string> toks;
      for (const auto& in : tr.cycles[c].inputs) {
        toks.push_back(in.name + "=" + in.value);
      }
      if (!out.empty()) {
        out += " | ";
      }
      out += "cyc" + std::to_string(c) + ": " + join_capped(toks, 12);
    }
    return out;
  };

  absl::flat_hash_map<int, size_t> prop_ix;  // encoder occ -> res.props index
  bool any_guarded = false;                  // R1 Phase 2: some property sits in an if/match arm
  bool any_refuted = false, any_unknown = false;
  int split_checks = 0;
  const Split_pick verify_split
      = (opts.partitions >= 2 && opts.split != "none" && !opts.split.empty()) ? pick_split_signal(design, opts.split, 8) : Split_pick{};

  // Per-cycle snapshot for `past(x, n)` monitor binds: the terms this cycle
  // asserted, kept so a later cycle can name them. Holds handles to terms the
  // solver already owns — no re-encoding, and nothing is added unless a monitor
  // actually carries a delayed bind.
  struct Mon_cycle {
    Io_name_map<Val> inputs;
    Io_name_map<Val> outputs;
    Io_name_map<Val> state;
  };
  std::vector<Mon_cycle> mon_hist;
  mon_hist.reserve(static_cast<size_t>(total_cyc));
  std::vector<bool> mon_hist_noted(monitors != nullptr ? monitors->size() : 0, false);

  // Per-property cone keys are built once EVERY property is registered: a
  // monitor that reads `past(x, n)` registers its properties only from cycle n,
  // and a key must cover every assumption in force.
  int cone_key_cyc = 0;
  for (size_t mi = 0; monitors != nullptr && mi < monitors->size(); ++mi) {
    for (const auto& b : (*monitors)[mi].binds) {
      cone_key_cyc = std::max(cone_key_cyc, b.delay);
    }
  }
  cone_key_cyc = std::min(cone_key_cyc, std::max(0, total_cyc - 1));
  std::string vac_base;  // assume cones + setup + depth, for the vacuity memo
  // The footprint of each obligation's cone (by prop index; none = unknown, so
  // every assume in force meets it), and for a goal that is the same obligation
  // as an earlier one of this run, that one's index (-1 = none).
  absl::flat_hash_map<size_t, Encoded::Footprint> footprint_of;
  std::vector<int> twin_of;
  auto is_twin = [&twin_of](size_t ix) { return ix < twin_of.size() && twin_of[ix] >= 0; };
  // ABC bmc3 pre-pass: opt-in (formal.abc, or a reuse/pdr/abc_mem option).
  // LHD_VERIFY_ABC=0 forces it off.
  const char* abc_env = livehd::debug::env<"LHD_VERIFY_ABC">();
  const bool abc_bmc_on = (abc_env == nullptr || std::string_view{abc_env} != "0") && (opts.abc || opts.seq_reuse != 0 || opts.pdr || opts.abc_mem);
  absl::flat_hash_set<std::string> abc_vac_ok;  // scopes whose assumes ABC showed consistent over the window
  for (int cyc = 0; cyc < total_cyc; ++cyc) {
    const bool checking = phase_run ? (cyc >= reset_hold) : true;

    if (cyc > 0) {  // fresh-var state pinning (keeps per-cycle terms shallow)
      // Named `s<cyc>_<flop>` like the cycle-0 state (`s0_<flop>`), NOT by a
      // running counter: `state` is a hash map, so a counter numbered the
      // flops in per-process order and the serialized obligation — which is
      // the verify cache KEY — spelled `st0` for a_r in one run and for b_r
      // in the next (measured: 0/2/1 warm hits over three identical runs of a
      // two-register sidecar).
      Io_name_map<Val> ns;
      for (const auto& [key, pv] : state) {
        cvc5::Term s = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(pv.width)), "s" + std::to_string(cyc) + "_" + key);
        assert_formula(tm.mkTerm(cvc5::Kind::EQUAL, {s, pv.term}));
        ns[key] = Val{s, pv.width, pv.is_signed};
        if (mining_on) {
          sym2key[s.getId()] = key;
          sym2cyc[s.getId()] = cyc;
        }
      }
      state = std::move(ns);
      Io_name_map<cvc5::Term> nm;
      for (const auto& [key, pv] : mem) {
        cvc5::Term s = tm.mkConst(pv.getSort(), "m" + std::to_string(cyc) + "_" + key);
        assert_formula(tm.mkTerm(cvc5::Kind::EQUAL, {s, pv}));
        nm[key] = s;
      }
      mem = std::move(nm);
    }
    if (mining_on) {
      cyc_state.push_back(state);  // the state view AT this cycle (base-proof frames)
    }
    if (wdump != nullptr) {
      dbg_state.push_back(state);
    }

    Io_name_map<Val> sh;
    for (const auto& [name, info] : ins) {
      cvc5::Term t
          = hold_declared_range(tm, tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(info.w)), "c" + std::to_string(cyc) + "_" + name), info.w, info.range);
      if (auto rit = reset_negset.find(name); rit != reset_negset.end()) {
        const bool assert_reset = phase_reset || (phase_run && cyc < reset_hold);
        const bool negreset = rit->second;
        const bool drive_zero = assert_reset ? negreset : !negreset;
        cvc5::Term lvl = drive_zero ? tm.mkBitVector(static_cast<uint32_t>(info.w), 0)
                                    : tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(info.w), 0)});
        assert_formula(tm.mkTerm(cvc5::Kind::EQUAL, {t, lvl}));
      }
      sh[name] = Val{t, info.w, info.sgn};
      if (opts.witness) {
        wit_ins.push_back({cyc, name, t});
      }
    }
    for (const auto& [k, v] : state) {
      sh[k] = v;
    }

    Encoded e = enc.encode(design, &sh, "d" + std::to_string(cyc) + "_", &mem, &reads);
    if (cyc == 0) {
      mem0 = e.cur_mem;  // every memory's start, a child's too (start_mem has the top's)
    }
    if (!e.ok) {
      res.verdict = Verdict::Undecided;
      res.unsupported = e.unsupported;  // refusal, not a budget-out
      res.detail += "; encode failed: " + e.error;
      res.elapsed_work = now_ms(t0);
      return res;
    }
    for (const auto& [l, r] : e.equalities) {
      assert_formula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
    }

    // Process one Encoded's property conds (the design's, or a monitor's),
    // SORTED by walk occ (outputs is a hash map — unsorted iteration would make
    // frontier order, witness text and solver behavior run-varying). occ_base
    // namespaces each source so a monitor's occ 0 never collides with the
    // design's; `mon` supplies the block name + generated-line -> original loc.
    // `unanchored` >= 0 REGISTERS a monitor's obligations without checking
    // them (the monitor loop below): 0 at cycle 0, before the monitor has the
    // history its window/past() reads, so every strategy lists obligations in
    // the same order (design, then monitors by index) whatever its bound; > 0
    // (the history it needs) on the LAST unrolled cycle when no cycle ever had
    // it -- the obligation is then checked nowhere and says so.
    auto process_props = [&](const Encoded& eo, int occ_base, const Monitor* mon, int unanchored) {
      struct Ob {
        Prop_key k;
        Val cond;
      };
      std::vector<Ob> obs;
      absl::flat_hash_map<int, Val> guards;  // encoder occ -> raw antecedent (R1 Phase 2)
      for (const auto& [name, v] : eo.outputs) {
        if (auto k = parse_prop_key(name)) {
          obs.push_back({std::move(*k), v});
        } else if (auto g = parse_guard_key(name)) {
          guards.emplace(*g, v);
        }
      }
      std::sort(obs.begin(), obs.end(), [](const Ob& a, const Ob& b) { return a.k.occ < b.k.occ; });

      // Unchecked assumes of THIS cycle go in first. Asserts are checked in
      // occurrence order, so an assert placed before an env assume (Ibex's core
      // before its ibex_env wrapper) was checked without that cycle's assume,
      // and could be refuted by a trace that breaks it (SVA: assumes hold in
      // every cycle, the failing one included).
      if (!opts.ignore_assumes) {
        for (const auto& ob : obs) {
          if (!is_assume_kind(ob.k.kind)) {
            continue;
          }
          const int occ_key = occ_base + ob.k.occ;
          std::string aclass;
          std::string scope = mon != nullptr ? mon->scope : std::string{};
          if (auto it = prop_ix.find(occ_key); it != prop_ix.end()) {
            aclass = res.props[it->second].aclass;
            scope = res.props[it->second].scope;
          } else {
            auto ac = occ_aclass.find(occ_key);
            aclass = ac != occ_aclass.end() ? ac->second : std::string{"internal"};
            if (mon == nullptr) {  // first cycle: not registered yet, and in force only in its unit all the same
              const auto pit = eo.prop_instance.find(ob.k.occ);
              scope = unit_scope(eo, pit != eo.prop_instance.end() ? pit->second : std::string{});
            }
          }
          if (!is_unchecked_assume_class(aclass)) {
            continue;
          }
          if (!checking && is_contract_fact(ob.k.msg)) {
            continue;  // its other side is not checked in this cycle
          }
          const int w = ob.cond.width > 0 ? ob.cond.width : 1;
          assert_scoped(scope, tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, ob.cond, w), tm.mkBitVector(static_cast<uint32_t>(w), 0)}));
        }
      }

      // Batch check, as yosys-smtbmc does: one query for every pending
      // design-tier obligation of this cycle. UNSAT proves them all at once;
      // otherwise the per-obligation loop below runs unchanged.
      // LHD_VERIFY_BATCH=0 turns it off (local experiment knob).
      absl::flat_hash_set<size_t> batch_done;
      const char* batch_env = livehd::debug::env<"LHD_VERIFY_BATCH">();
      if (mon == nullptr && (batch_env == nullptr || std::string_view{batch_env} != "0")) {
        std::vector<size_t> bix;
        std::vector<cvc5::Term> bads;
        std::vector<cvc5::Term> holdv;
        std::vector<std::string> bkeys;
        bool all_known = true;
        for (const auto& ob : obs) {
          auto it = prop_ix.find(occ_base + ob.k.occ);
          if (it == prop_ix.end()) {
            all_known = false;  // first cycle: obligations not registered yet
            break;
          }
          const size_t ix = it->second;
          auto& pr = res.props[ix];
          if (pr.kind == "assume" && (opts.ignore_assumes || is_unchecked_assume_class(pr.aclass))) {
            continue;
          }
          const bool now = pr.kind == "assert_always" ? true : checking;
          if (!now || pr.refuted_at >= 0 || pr.undecided_at >= 0 || (budget_spent() && pr.proven_to >= 0) || !act_of(pr.scope).isNull() || pr.cone_reused
              || is_twin(ix) || pr.abc_proven || cyc < pr.abc_first_fail) {
            continue;
          }
          const int w = ob.cond.width > 0 ? ob.cond.width : 1;
          cvc5::Term zero = tm.mkBitVector(static_cast<uint32_t>(w), 0);
          cvc5::Term bad = tm.mkTerm(cvc5::Kind::EQUAL, {fit_to(tm, ob.cond, w), zero});
          std::string key;
          if (opts.verify_cache_lookup) {
            key = verify_obligation_key(asserted, bad, opts, pr.scope);
          }
          bix.push_back(ix);
          bads.push_back(bad);
          holdv.push_back(tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, ob.cond, w), zero}));
          bkeys.push_back(std::move(key));
        }
        if (all_known && !bix.empty()) {
          // Cache hits are settled here too, so the keys stay consistent run to run.
          std::vector<size_t> todo;
          for (size_t i = 0; i < bix.size(); ++i) {
            if (!bkeys[i].empty() && opts.verify_cache_lookup(bkeys[i])) {
              res.props[bix[i]].proven_to = cyc;
              batch_done.insert(bix[i]);
            } else {
              todo.push_back(i);
            }
          }
          if (todo.size() >= 2) {
            std::vector<cvc5::Term> any_bad;
            for (auto i : todo) {
              any_bad.push_back(bads[i]);
            }
            const auto tq = livehd::work_clock::now();
            cvc5::Result r = budget_check(tm.mkTerm(cvc5::Kind::OR, any_bad));
            if (r.isUnsat()) {
              const long long ms = now_ms(tq);
              for (auto i : todo) {
                auto& pr = res.props[bix[i]];
                pr.proven_to = cyc;
                pr.solve_work += ms / static_cast<long long>(todo.size());
                if (opts.verify_cache_store && !bkeys[i].empty()) {
                  opts.verify_cache_store(std::string{bkeys[i]});
                }
                batch_done.insert(bix[i]);
              }
            }
          }
          for (size_t i = 0; i < bix.size(); ++i) {
            if (batch_done.contains(bix[i])) {
              assert_scoped("", holdv[i]);  // frontier fact, as the per-obligation path does
            }
          }
        }
      }

      for (const auto& ob : obs) {
        size_t ix;
        const int occ_key = occ_base + ob.k.occ;
        if (unanchored >= 0 && is_assume_kind(ob.k.kind)) {
          // Registration only covers OBLIGATIONS: an unchecked assume
          // (assume_nocheck, assume_check=false, the compile tier's ignored
          // assumes) is a constraint that, with no anchored cycle, constrains
          // nothing -- registering it would let the induction rung assert it.
          if (opts.ignore_assumes || !opts.assume_check || ob.k.kind == "assume_nocheck") {
            continue;
          }
          if (auto ac = occ_aclass.find(occ_key); ac != occ_aclass.end() && is_unchecked_assume_class(ac->second)) {
            continue;
          }
        }
        if (auto it = prop_ix.find(occ_key); it != prop_ix.end()) {
          ix = it->second;
        } else {
          ix = res.props.size();
          prop_ix.emplace(occ_key, ix);
          Prop_result pr;
          pr.kind = is_assume_kind(ob.k.kind) ? "assume" : ob.k.kind;
          pr.loc = ob.k.loc;
          pr.msg = ob.k.msg;
          if (pr.kind == "assume" && !opts.ignore_assumes) {
            // P1 classification from the probe; an unclassified assume (probe or
            // monitor-probe encode failed) defaults to the SOUND side: a proof
            // obligation, never a silent free constraint.
            auto ac = occ_aclass.find(occ_key);
            pr.aclass = ac != occ_aclass.end() ? ac->second : std::string{"internal"};
          }
          if (mon == nullptr) {
            if (auto pit = eo.prop_instance.find(ob.k.occ); pit != eo.prop_instance.end()) {
              pr.instance = pit->second;
            }
            pr.scope = unit_scope(eo, pr.instance);
          }
          if (mon == nullptr) {
            if (auto cit = eo.prop_cone.find(ob.k.occ); cit != eo.prop_cone.end()) {
              pr.cone_nodes = cit->second.nodes;
              pr.cone_state = cit->second.state;
            }
            if (auto dit = eo.prop_cone_digest.find(ob.k.occ); dit != eo.prop_cone_digest.end()) {
              pr.cone_digest = dit->second;
            }
            if (auto fit = eo.prop_footprint.find(ob.k.occ); fit != eo.prop_footprint.end()) {
              footprint_of[ix] = fit->second;
            }
          } else if (auto cit = eo.prop_cone_inputs.find(ob.k.occ); cit != eo.prop_cone_inputs.end()) {
            // A sidecar block is its own monitor graph, so its own cone stops
            // at the bind boundary. Continue in the DESIGN: each monitor input
            // the property reaches is a bind, so seed from the signal behind
            // it and walk once, which counts shared logic only once.
            std::vector<hhds::Occurrence_pin> seeds;
            int prim_inputs = 0;
            std::vector<std::string> bound_inputs;
            bool seeded = true;  // every bind it reads has its design cone
            for (const auto& ident : cit->second) {
              for (const auto& b : mon->binds) {
                if (b.ident != ident) {
                  continue;
                }
                if (b.src == Monitor::Bind::Src::input) {
                  ++prim_inputs;  // a primary input is its own cone
                  bound_inputs.push_back(b.key);
                } else if (auto sit = e.cone_seed.find(b.key); sit != e.cone_seed.end()) {
                  seeds.push_back(sit->second);
                } else {
                  seeded = false;
                }
                break;
              }
            }
            if (seeded) {
              auto fp = cone_footprint_over(seeds);
              for (const auto& nm : bound_inputs) {
                fp.nodes.push_back(footprint_id("in:" + nm));
                fp.inputs.push_back(nm);
              }
              std::sort(fp.nodes.begin(), fp.nodes.end());
              footprint_of[ix] = std::move(fp);
            }
            const auto cs = cone_over(seeds);
            pr.cone_nodes = cs.nodes + prim_inputs;
            pr.cone_state = cs.state;
            // Sidecar digest: the monitor's own cone, the binds it reaches, and
            // the design cone behind those binds.
            if (auto dit = eo.prop_cone_digest.find(ob.k.occ); dit != eo.prop_cone_digest.end()) {
              std::vector<std::string> bind_names;
              for (const auto& ident : cit->second) {
                for (const auto& b : mon->binds) {
                  if (b.ident == ident) {
                    bind_names.push_back(ident + "=" + b.key);
                    break;
                  }
                }
              }
              std::sort(bind_names.begin(), bind_names.end());
              std::string d = "mon:" + dit->second + "|binds:";
              for (const auto& bn : bind_names) {
                d += bn + ",";
              }
              d += "|design:" + cone_digest_over(seeds, &e.box_context);
              pr.cone_digest = std::to_string(std::hash<std::string>{}(d)) + "-" + dit->second.substr(0, 8);
            }
          }
          if (mon != nullptr) {
            pr.block = mon->block;
            pr.scope = mon->scope;
            // The fproperty loc points into the GENERATED monitor source; map
            // its line back to the user's formal-block statement.
            if (auto colon = pr.loc.rfind(':'); colon != std::string::npos) {
              int line = std::atoi(pr.loc.c_str() + colon + 1);
              if (auto lit = mon->line2loc.find(line); lit != mon->line2loc.end()) {
                pr.loc = lit->second;
              }
            }
          }
          res.props.push_back(std::move(pr));
        }
        auto& pr = res.props[ix];
        const int w = ob.cond.width > 0 ? ob.cond.width : 1;
        cvc5::Term zero = tm.mkBitVector(static_cast<uint32_t>(w), 0);
        cvc5::Term holds = tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, ob.cond, w), zero});

        // R1 Phase 2 — note that this obligation is `guard implies cond` (written
        // inside an `if`/`match` arm). Only the FLAG is taken from the per-cycle
        // frames; the vacuity question itself is asked once at the end over a
        // FREE frame, never over these cycles — see the check after the loop for
        // why the unrolled window is the wrong measure.
        if (guards.contains(ob.k.occ)) {
          pr.guarded = true;
          any_guarded = true;
        }

        if (unanchored >= 0) {
          // Checked at NO cycle: an obligation, never a silent pass (and never
          // missing from the table, which would read as "nothing to check").
          // The bound option is what forbade the check: REFUTED-unchecked.
          const bool obligation = pr.kind != "assume" || (!opts.ignore_assumes && !is_unchecked_assume_class(pr.aclass));
          if (unanchored > 0 && obligation && pr.undecided_why.empty()) {
            pr.undecided_why = std::format(
                "never checked: its window/past() needs {} cycle(s) of history, deeper than formal.bound={} ({} cycle(s) "
                "unrolled incl. {} reset-hold); raise --set formal.bound to at least {}",
                unanchored, N, total_cyc, reset_hold, unanchored - reset_hold + 1);
          }
          continue;
        }

        if (pr.kind == "assume") {
          // Compile tier (ignore_assumes): a design assume is a no-op here — the
          // pass.formal driver proves assumes separately and only PROVEN ones
          // become hypotheses, so an unproven / input assume must not prune any
          // assert's proof. The prop still occupies its occ slot (it stays
          // Unknown) so downstream occ correlation is unperturbed.
          if (opts.ignore_assumes) {
            continue;
          }
          if (is_unchecked_assume_class(pr.aclass)) {
            // assume_nocheck: a free environment constraint by explicit user
            // fiat, in force at EVERY cycle, reset prologue included (SVA
            // semantics — otherwise an assert_always checked during the
            // prologue would run unconstrained and false-refute). A
            // contradiction with the driven reset behavior is caught by the
            // vacuity check below. Disclosed distinctly.
            // SCOPED: a formal block's env assume constrains only that block's
            // own obligations, so two blocks with mutually-exclusive assumes no
            // longer poison each other into a global "assume set contradictory".
            if (checking || !is_contract_fact(pr.msg)) {
              assert_scoped(pr.scope, holds);
            }
            continue;
          }
          // input / internal (prove-then-use): fall through to the obligation
          // path — checked per cycle like a plain assert, and the UNSAT
          // branch's frontier fact IS the "use": the assume only ever
          // constrains cycles where it was just PROVEN (rule A). A refute is a
          // hard error; an unknown assume stops being checked and never
          // constrains anything.
        }
        if (batch_done.contains(ix)) {
          continue;  // settled by the batch check above
        }
        if (is_twin(ix)) {
          continue;  // the same obligation as an earlier one: it takes that one's result
        }
        if (pr.cone_reused || pr.abc_proven || cyc < pr.abc_first_fail) {
          if (pr.kind == "assert_always" || checking) {
            // cone unchanged since a full-depth proof, or ABC showed it cannot fail here
            pr.proven_to = cyc;
            assert_scoped(pr.scope, holds);
          }
          continue;
        }
        const bool check_now = pr.kind == "assert_always" ? true : checking;
        if (!check_now || pr.refuted_at >= 0 || pr.undecided_at >= 0) {
          continue;  // outside this property's window, or already resolved/stuck
        }
        // Total-budget FREEZE: once the budget is spent, stop DEEPENING an
        // obligation that already has a bounded proof — keep it at the depth it
        // reached instead of re-burning the floor at every remaining cycle. A
        // never-resolved obligation (proven_to < 0) still gets one floored attempt
        // below, so it earns a real Unknown/CEX rather than a silent "not checked".
        if (budget_spent() && pr.proven_to >= 0) {
          if (auto lc = last_check_ms.find(ix); pr.kind != "assume" || lc == last_check_ms.end() || lc->second >= cheap_check_ms) {
            budget_capped = true;
            budget_frozen.insert(ix);
            continue;
          }
        }
        cvc5::Term bad = tm.mkTerm(cvc5::Kind::EQUAL, {fit_to(tm, ob.cond, w), zero});
        // This obligation's scope literal: forced TRUE for the check, so its own
        // block's assumes bind while every sibling block's stay free (inert).
        const cvc5::Term pact = act_of(pr.scope);
        std::string ckey = verify_obligation_key(asserted, bad, opts, pr.scope);
        bool cached = opts.verify_cache_lookup && opts.verify_cache_lookup(ckey);
        bool unsat = cached;
        bool sat = false;
        std::string unknown_reason;                  // cvc5's own reason when this obligation comes back undecided
        const auto tob = livehd::work_clock::now();  // per-obligation solve_work (P2)
        last_check_floored = false;                  // budget_check re-arms this per check; a cached hit never solves
        if (!cached && !verify_split.name.empty()) {
          auto sit = sh.find(verify_split.name);
          if (sit != sh.end()) {
            ++split_checks;
            const uint64_t nvals = uint64_t{1} << verify_split.width;
            unsat = true;
            for (uint64_t v = 0; v < nvals; ++v) {
              cvc5::Term vc = tm.mkBitVector(static_cast<uint32_t>(sit->second.width), v);
              cvc5::Term cube_bad = tm.mkTerm(cvc5::Kind::AND, {bad.substitute(sit->second.term, vc), tm.mkTerm(cvc5::Kind::EQUAL, {sit->second.term, vc})});
              cvc5::Result cr = budget_check(cube_bad, pact);
              if (cr.isSat()) {
                sat = true;
                unsat = false;
                break;
              }
              if (!cr.isUnsat()) {
                unsat = false;
                unknown_reason = cvc5_undecided_detail(cr, opts.work_budget);
                break;
              }
            }
          }
        }
        if (!cached && !unsat && !sat) {
          // A poor selector is only an accelerator miss: fall back to the
          // monolithic obligation so splitting can never weaken the verdict.
          cvc5::Result r = budget_check(bad, pact);
          unsat = r.isUnsat();
          sat = r.isSat();
          if (!unsat && !sat) {
            unknown_reason = cvc5_undecided_detail(r, opts.work_budget);
          }
        }
        if (!cached) {
          last_check_ms[ix] = now_ms(tob);
          pr.solve_work += last_check_ms[ix];
          if (last_check_floored) {
            floored_units.insert(ix);  // this OBLIGATION ran past the soft total (counted once, not per cycle)
          }
        }
        if (unsat) {
          pr.proven_to = cyc;
          if (!cached && opts.verify_cache_store) {
            opts.verify_cache_store(std::move(ckey));
          }
          // Frontier assume: an entailed fact — later obligations (same cycle
          // included) and deeper cycles solve in the pruned space. Scoped: the
          // fact was proven UNDER this obligation's scope, so it may only be
          // reused there (a design-tier fact stays unconditional and global).
          assert_scoped(pr.scope, holds);
        } else if (sat) {
          pr.refuted_at = cyc;
          if (wdump != nullptr) {
            auto esc = [](std::string_view s) {
              std::string o;
              for (unsigned char c : s) {
                o += (c <= ' ' || c == '%' || c > '~') ? std::format("%{:02x}", c) : std::string(1, static_cast<char>(c));
              }
              return o;
            };
            if (std::FILE* f = std::fopen(wdump, "a"); f != nullptr) {
              std::fprintf(f, "P %s %d\n", esc(pr.msg).c_str(), cyc);
              for (const auto& wi : wit_ins) {
                if (wi.cyc <= cyc) {
                  if (cvc5::Term v = solver.getValue(solver_term(wi.t)); !v.isNull()) {
                    std::fprintf(f, "I %d %s %s\n", wi.cyc, esc(wi.name).c_str(), v.getBitVectorValue(2).c_str());
                  }
                }
              }
              for (size_t c = 0; c < dbg_state.size() && static_cast<int>(c) <= cyc; ++c) {
                for (const auto& [key, v] : dbg_state[c]) {
                  if (cvc5::Term x = solver.getValue(solver_term(v.term)); !x.isNull() && x.getSort().isBitVector()) {
                    std::fprintf(f, "S %zu %s %s\n", c, esc(key).c_str(), x.getBitVectorValue(2).c_str());
                  }
                }
              }
              std::fclose(f);
            }
          }
          pr.trace = build_input_trace(cyc);  // model valid only until the next assert
          pr.witness = witness_string(pr.trace);
          any_refuted = true;
        } else {
          pr.undecided_at = cyc;
          if (pr.undecided_why.empty() && !unknown_reason.empty()) {
            pr.undecided_why = "solver gave up at cycle " + std::to_string(cyc) + unknown_reason;
          }
          if (pr.kind != "assume") {
            any_unknown = true;  // an unproven internal assume is unused, not a run-degrader
          }
          if (opts.spec_mining_work > 0) {
            unknown_bad[ix] = bad;  // remember the toxic term for the post-run timeout-core
          }
        }
      }
    };
    process_props(e, /*occ_base=*/0, nullptr, /*unanchored=*/-1);

    // HISTORY for `past(x, n)` binds: keep this cycle's input symbols, outputs
    // and (pre-transition) state so a delayed bind can name the very term that
    // was asserted `n` cycles ago. Cheap — these are handles to terms the
    // solver already holds, not new encodings.
    mon_hist.push_back(Mon_cycle{sh, e.outputs, state});

    // Formal-block monitors: encode each with its inputs bound to THIS cycle's
    // design signals (current state / this cycle's input symbols / this cycle's
    // outputs), then run its obligations through the identical machinery. A
    // bind with `delay > 0` reaches back into mon_hist instead (`past`).
    for (size_t mi = 0; monitors != nullptr && mi < monitors->size(); ++mi) {
      const Monitor& mon = (*monitors)[mi];
      if (mon.graph == nullptr) {
        continue;
      }
      // Not enough history yet: this cycle cannot witness the property at all,
      // so SKIP it rather than bind an unconstrained symbol (which would invent
      // history and can only produce spurious counterexamples). Disclosed once
      // per monitor in the verdict detail.
      int max_delay = 0;
      for (const auto& b : mon.binds) {
        max_delay = std::max(max_delay, b.delay);
      }
      res.max_history = std::max(res.max_history, max_delay);
      // Before the history exists the obligations are REGISTERED, never
      // checked (binds read the current cycle; nothing is asserted): at cycle 0,
      // so the walk order is the same for every strategy and bound, and again on
      // the last cycle when the whole unroll ends before ANY cycle has the
      // history -- the obligations are then checked nowhere and surface as
      // undecided rows whose reason names the bound, instead of vanishing (a run
      // that "found no obligations" would otherwise read as nothing to check).
      const bool unanchored = cyc < max_delay;
      const bool last_cycle = cyc + 1 >= total_cyc;
      if (unanchored) {
        if (!mon_hist_noted[mi]) {
          mon_hist_noted[mi] = true;
          res.detail += "; monitor '" + mon.block + "' needs " + std::to_string(max_delay) + " cycle(s) of history: obligations unchecked before cycle "
                        + std::to_string(max_delay);
        }
        if (cyc != 0 && !last_cycle) {
          continue;
        }
      }
      Io_name_map<Val> msh;
      bool bind_ok = true;
      for (const auto& b : mon.binds) {
        const Val* v = nullptr;
        // `past(x, n)`: resolve against the cycle n steps back. mon_hist was
        // just extended with this cycle, so index from its END. (Registration
        // of an unanchored monitor reads the current cycle: nothing is checked.)
        const size_t back = unanchored ? 0 : static_cast<size_t>(b.delay);
        const Mon_cycle& src_cyc = mon_hist[mon_hist.size() - 1 - back];
        switch (b.src) {
          case Monitor::Bind::Src::input: {
            if (auto it = src_cyc.inputs.find(b.key); it != src_cyc.inputs.end()) {
              v = &it->second;
            }
            break;
          }
          case Monitor::Bind::Src::output: {
            if (auto it = src_cyc.outputs.find(b.key); it != src_cyc.outputs.end()) {
              v = &it->second;
            }
            break;
          }
          case Monitor::Bind::Src::state: {
            if (auto it = src_cyc.state.find(b.key); it != src_cyc.state.end()) {
              v = &it->second;
            }
            break;
          }
        }
        if (v == nullptr) {  // validated at setup; defensive: fail loudly, not silently
          res.verdict = Verdict::Undecided;
          res.detail += "; monitor '" + mon.block + "' binding '" + b.ident + "' <- '" + b.key + "' did not resolve";
          res.elapsed_work = now_ms(t0);
          bind_ok = false;
          break;
        }
        msh[b.ident] = *v;
      }
      if (!bind_ok) {
        return res;
      }
      Encoded me = enc.encode(mon.graph, &msh, "m" + std::to_string(mi) + "c" + std::to_string(cyc) + "_", nullptr, nullptr);
      if (!me.ok) {
        res.verdict = Verdict::Undecided;
        res.detail += "; monitor '" + mon.block + "' encode failed: " + me.error;
        res.elapsed_work = now_ms(t0);
        return res;
      }
      if (unanchored) {
        process_props(me, /*occ_base=*/static_cast<int>((mi + 1) * 100000), &mon, /*unanchored=*/last_cycle ? max_delay : 0);
        continue;
      }
      for (const auto& [l, r] : me.equalities) {
        assert_formula(tm.mkTerm(cvc5::Kind::EQUAL, {l, r}));
      }
      process_props(me, /*occ_base=*/static_cast<int>((mi + 1) * 100000), &mon, /*unanchored=*/-1);
    }

    if (cyc == cone_key_cyc && opts.verify_cache_lookup) {
      // Per-property cone keys: an assert whose cone, assumption cones and run
      // setup all match an earlier full-depth proof keeps that proof. Its truth
      // only depends on those cones, so edits elsewhere cannot change it.
      std::vector<std::string> adig;
      for (const auto& pr : res.props) {
        if (pr.kind == "assume") {
          adig.push_back(pr.cone_digest.empty() ? std::string{"?"} : pr.cone_digest);
        }
      }
      std::sort(adig.begin(), adig.end());
      std::vector<std::string> rnames;
      for (const auto& [nm, neg] : reset_negset) {
        rnames.push_back(std::format("{}:{}", nm, neg ? 1 : 0));
      }
      std::sort(rnames.begin(), rnames.end());
      std::string setup = std::format("hold={};run={};rst={};ia={};", reset_hold, phase_run ? 1 : 0, phase_reset ? 1 : 0, opts.ignore_assumes ? 1 : 0);
      for (const auto& r : rnames) {
        setup += r + ",";
      }
      for (const auto& a : adig) {
        setup += "a:" + a + ",";
      }
      if (std::find(adig.begin(), adig.end(), "?") == adig.end()) {
        vac_base = "pvac1:" + std::to_string(std::hash<std::string>{}(setup)) + ":cyc" + std::to_string(total_cyc) + ":";
      }
      // The key of a goal is its footprint (Encoded::Footprint), not the run:
      // its cone, the assumes in force in its scope whose cones meet it --
      // directly or through other such assumes -- and the reset length only
      // when the cone holds state whose value when reset ends depends on it.
      // An assume that meets neither the cone nor those assumes constrains
      // values the goal does not read, so its edits leave the goal true. A
      // contradictory assume set is not reused away: the vacuity check below
      // still runs on every changed set, and only a proof that survived it is
      // stored. The instance path is not in the key either, so two instances
      // of one unit that pose the same obligation share one proof. Checked
      // assumes (prove-then-use) are keyed and stored like asserts.
      std::string base_setup = std::format("run={};rst={};ia={};", phase_run ? 1 : 0, phase_reset ? 1 : 0, opts.ignore_assumes ? 1 : 0);
      for (const auto& r : rnames) {
        base_setup += r + ",";
      }
      // The ids that join footprints: the cone's own, plus a reset input that
      // is not the run's (an input the solver leaves free).
      auto ids_of = [&](const Encoded::Footprint& fp) {
        std::vector<uint64_t> ids = fp.nodes;
        for (const auto& r : fp.reset_inputs) {
          if (reset_negset.find(r) == reset_negset.end()) {
            ids.push_back(footprint_id("in:" + r));
          }
        }
        return ids;
      };
      auto needs_hold = [&](const Encoded::Footprint& fp) {
        if (fp.unreset_state) {
          return true;
        }
        return std::any_of(fp.reset_inputs.begin(), fp.reset_inputs.end(), [&](const std::string& r) { return reset_negset.find(r) == reset_negset.end(); });
      };
      // Per scope: the assumes in force there by fiat (its own and the design
      // tier's), joined into groups by a shared footprint id.
      struct Scope_index {
        std::vector<size_t> elig;
        std::vector<int> parent;
        absl::flat_hash_map<uint64_t, int> owner;
        std::vector<int> unknown;  // assumes with no footprint: they meet every cone
      };
      absl::flat_hash_map<std::string, Scope_index> scope_index;
      auto find_root = [](std::vector<int>& parent, int x) {
        while (parent[static_cast<size_t>(x)] != x) {
          parent[static_cast<size_t>(x)] = parent[static_cast<size_t>(parent[static_cast<size_t>(x)])];
          x = parent[static_cast<size_t>(x)];
        }
        return x;
      };
      auto index_of = [&](const std::string& scope) -> Scope_index& {
        auto [it, fresh] = scope_index.try_emplace(scope);
        if (!fresh) {
          return it->second;
        }
        auto& si = it->second;
        // Only the assumes in force by fiat constrain a goal's runs. A checked
        // assume is a goal itself (prove-then-use): once proven it is implied by
        // the rest, so a goal's truth never depends on it.
        for (size_t i = 0; i < res.props.size(); ++i) {
          const auto& a = res.props[i];
          if (a.kind == "assume" && !opts.ignore_assumes && is_unchecked_assume_class(a.aclass) && (a.scope == scope || a.scope.empty())) {
            si.elig.push_back(i);
          }
        }
        si.parent.resize(si.elig.size());
        for (size_t li = 0; li < si.elig.size(); ++li) {
          si.parent[li] = static_cast<int>(li);
          const auto fit = footprint_of.find(si.elig[li]);
          if (fit == footprint_of.end()) {
            si.unknown.push_back(static_cast<int>(li));
            continue;
          }
          for (const auto id : ids_of(fit->second)) {
            auto [oit, ofresh] = si.owner.try_emplace(id, static_cast<int>(li));
            if (!ofresh) {
              const int ra = find_root(si.parent, static_cast<int>(li));
              const int rb = find_root(si.parent, oit->second);
              si.parent[static_cast<size_t>(ra)] = rb;
            }
          }
        }
        return si;
      };
      for (size_t ix = 0; ix < res.props.size(); ++ix) {
        auto& pr = res.props[ix];
        if (pr.cone_digest.empty() || (pr.kind == "assume" && (opts.ignore_assumes || is_unchecked_assume_class(pr.aclass)))) {
          continue;
        }
        auto& si = index_of(pr.scope);
        const auto gfit = footprint_of.find(ix);
        std::vector<size_t> clo;
        if (gfit == footprint_of.end()) {
          clo = si.elig;  // an unknown cone meets every assume in force
        } else {
          absl::flat_hash_set<int> roots;
          for (const auto id : ids_of(gfit->second)) {
            if (const auto oit = si.owner.find(id); oit != si.owner.end()) {
              roots.insert(find_root(si.parent, oit->second));
            }
          }
          for (size_t li = 0; li < si.elig.size(); ++li) {
            if (roots.contains(find_root(si.parent, static_cast<int>(li)))) {
              clo.push_back(si.elig[li]);
            }
          }
          for (const int li : si.unknown) {
            clo.push_back(si.elig[static_cast<size_t>(li)]);
          }
        }
        std::erase(clo, ix);
        bool hold = !phase_run || pr.kind == "assert_always" || gfit == footprint_of.end() || needs_hold(gfit->second);
        std::vector<std::string> cd;
        std::set<std::string> ranges;
        auto note_ranges = [&](const Encoded::Footprint& fp) {
          for (const auto& nm : fp.inputs) {
            if (const auto rit = ranged_ports.find(nm); rit != ranged_ports.end()) {
              ranges.insert(std::format("{}={}..{}", nm, rit->second.first, rit->second.second));
            }
          }
        };
        if (gfit != footprint_of.end()) {
          note_ranges(gfit->second);
        }
        for (const auto a : clo) {
          cd.push_back(res.props[a].cone_digest.empty() ? std::string{"?"} : res.props[a].cone_digest);
          const auto afit = footprint_of.find(a);
          hold = hold || afit == footprint_of.end() || needs_hold(afit->second);
          if (afit != footprint_of.end()) {
            note_ranges(afit->second);
          }
        }
        std::sort(cd.begin(), cd.end());
        std::string fsetup = base_setup + (hold ? std::format("hold={};", reset_hold) : std::string{});
        for (const auto& r : ranges) {
          fsetup += "r:" + r + ",";
        }
        for (const auto& d : cd) {
          fsetup += "a:" + d + ",";
        }
        // A closed unit's own goals and its callers' are told apart by their
        // assumes and cones, not by the instance path.
        const std::string scope_class = pr.scope.starts_with(k_unit_scope) ? std::string{"unit"} : pr.scope;
        const std::string base = "pcone4:" + pr.kind + ":" + scope_class + ":" + pr.cone_digest + ":" + std::to_string(std::hash<std::string>{}(fsetup));
        // A proof to a depth: the cycles of the whole run when the reset length
        // matters, else the checked steps after it.
        pr.cone_key = base + (hold ? ":cyc" + std::to_string(total_cyc) : ":steps" + std::to_string(total_cyc - reset_hold));
        pr.cone_key_any = base + ":any";
        pr.fp_assumes = static_cast<int>(clo.size());
        pr.fp_hold = hold;
        // An all-cycles proof covers any depth; a bounded one only its own.
        if (opts.verify_cache_lookup(pr.cone_key_any)) {
          pr.cone_reused = true;
          pr.cone_reused_any = true;
        } else if (opts.verify_cache_lookup(pr.cone_key)) {
          pr.cone_reused = true;
        }
        if (pr.cone_reused) {
          pr.reuse_by = "hash";
        }
      }
      // Two obligations of this run with one key are one obligation on other
      // values: solve the first, and give the others its result. Only when both
      // footprints are known and differ: one key over the very same values is
      // either the same goal written twice or two goals the digest does not
      // tell apart, and the second is not worth the risk.
      twin_of.assign(res.props.size(), -1);
      absl::flat_hash_map<std::string, size_t> first_of;
      for (size_t ix = 0; ix < res.props.size(); ++ix) {
        const auto& pr = res.props[ix];
        if (pr.cone_key.empty() || pr.cone_reused) {
          continue;
        }
        const auto [it, fresh] = first_of.try_emplace(pr.cone_key, ix);
        if (fresh) {
          continue;
        }
        const auto a = footprint_of.find(it->second);
        const auto b = footprint_of.find(ix);
        if (a != footprint_of.end() && b != footprint_of.end() && a->second.nodes != b->second.nodes) {
          twin_of[ix] = static_cast<int>(it->second);
        }
      }
    }

    // ABC bmc3 pre-pass: one cycle as an AIG with latches, unrolled by ABC. A
    // property it shows cannot fail is skipped below; one that first fails at
    // cycle c is skipped before c, so cvc5 only checks from c (and finds the
    // trace). Memories, uninterpreted cells and history binds stay with cvc5.
    // Not when a cvc5-only strategy was asked for (a named case split, invariant mining).
    const bool split_named = !verify_split.name.empty() && opts.split != "auto";
    if (cyc == 0 && cone_key_cyc == 0 && (mem.empty() || opts.abc_mem) && abc_bmc_on && !split_named && !mining_on) {
      const auto tabc = livehd::work_clock::now();
      Seq_model sm;
      bool ok = true;
      Io_name_map<Val> ash, acur;
      for (const auto& [name, info] : ins) {
        ash[name]
            = Val{hold_declared_range(tm, tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(info.w)), "ab_i_" + name), info.w, info.range), info.w, info.sgn};
        if (auto rit = reset_negset.find(name); rit != reset_negset.end()) {
          const cvc5::Term z = tm.mkBitVector(static_cast<uint32_t>(info.w), 0);
          const cvc5::Term o = tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {z});
          const cvc5::Term on = rit->second ? z : o;  // asserted level
          const cvc5::Term of = rit->second ? o : z;
          sm.pins.push_back(Seq_pin{ash[name].term, solver.simplify(on), solver.simplify(phase_reset ? on : of)});
        }
      }
      for (const auto& [key, v] : state) {
        acur[key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "ab_s_" + key), v.width, v.is_signed};
        ash[key] = acur[key];
      }
      Io_name_map<cvc5::Term> amem;
      Io_name_map<Val> areads;
      Encoded ae = enc.encode(design, &ash, "ab_", &amem, &areads);
      ok = ae.ok && (ae.equalities.empty() || opts.abc_mem);
      sm.inexact = !mem.empty() || !ae.equalities.empty() || !reads.empty();
      if (livehd::debug::env<"LHD_REUSE_DEBUG">() != nullptr) {
        for (const auto& [k, t] : mem) {
          std::fprintf(stderr, "abcmem: mem %s sort=%s kind=%s next=%d\n", k.c_str(), t.getSort().toString().c_str(),
                       std::format("{}", static_cast<int>(t.getKind())).c_str(), ae.next_mem.contains(k) ? 1 : 0);
        }
        for (const auto& [k, v] : reads) {
          std::fprintf(stderr, "abcmem: read %s w=%d next=%d\n", k.c_str(), v.width, ae.next_read.contains(k) ? 1 : 0);
        }
        for (const auto& [l, r] : ae.equalities) {
          std::fprintf(stderr, "abcmem: eq %s = %s\n", l.toString().substr(0, 60).c_str(), r.toString().substr(0, 100).c_str());
        }
      }
      if (ok && opts.abc_mem) {
        // Small memories become registers (one per entry bit) and asynchronous
        // reads are bound to their SELECT, so the model stays exact.
        for (const auto& [key, nx] : ae.next_mem) {
          const std::string want = "ab_" + key;
          cvc5::Term cur;
          std::vector<cvc5::Term> st{nx};
          std::unordered_set<cvc5::Term> seen;
          while (!st.empty() && cur.isNull()) {
            auto t = st.back();
            st.pop_back();
            if (!seen.insert(t).second) {
              continue;
            }
            if (t.getKind() == cvc5::Kind::CONSTANT && t.getSort().isArray() && t.hasSymbol() && t.getSymbol() == want) {
              cur = t;
            }
            for (const auto& c : t) {
              st.push_back(c);
            }
          }
          const auto so = nx.getSort();
          const auto aw = so.getArrayIndexSort().getBitVectorSize();
          const auto dw = so.getArrayElementSort().getBitVectorSize();
          if (!cur.isNull() && aw <= 8 && (uint64_t{1} << aw) * dw <= 16384) {
            sm.mems.push_back(Seq_mem{cur, nx});
          }
        }
        for (const auto& [lhs, rhs] : ae.equalities) {
          if (lhs.getKind() == cvc5::Kind::CONSTANT && lhs.getSort().isBitVector()) {
            sm.binds.emplace_back(lhs, rhs);
          }
        }
      }
      std::vector<std::string> sm_keys;  // the state key of each sm.regs entry, for a trace's start state
      for (const auto& [key, v] : state) {
        if (!ok) {
          break;
        }
        auto nit = ae.outputs.find("\x01nxt:" + key);
        sm_keys.push_back(key);
        sm.regs.push_back(Seq_reg{acur[key].term, nit != ae.outputs.end() ? fit_to(tm, nit->second, v.width) : acur[key].term,
                                  v.term.getKind() == cvc5::Kind::CONST_BITVECTOR ? v.term : cvc5::Term(), phase_run && bank_hold_keys.contains(key)});
      }
      std::vector<std::pair<size_t, std::string>> env_scope;  // env index -> scope
      std::vector<size_t> asked;                              // Seq_model::props index -> res.props index
      // Cross-version store: one directory per property identity. Line numbers
      // move between versions, so the identity is the label (msg), else the
      // property's position within its instance.
      std::vector<std::string> store_of(res.props.size());
      if (opts.seq_reuse != 0 || opts.pdr) {
        std::map<std::string, int> nth;
        for (size_t i = 0; i < res.props.size(); ++i) {
          const auto& pr = res.props[i];
          const std::string base = std::format("{}|{}{}|{}|{}|{}|", pr.kind, phase_run ? 1 : 0, phase_reset ? 1 : 0, pr.scope, pr.block, pr.instance);
          const std::string id = pr.msg.empty() ? base + "#" + std::to_string(nth[base]++) : base + "m:" + pr.msg;
          if (!opts.reuse_dir.empty()) {
            // The on-disk reuse directory uses this historical offset.
            const auto h = livehd::hash_util::fnv1a64(id, 1469598103934665603ULL);
            store_of[i] = std::format("{}/{:016x}", opts.reuse_dir, h);
            std::error_code ec;
            std::filesystem::create_directories(store_of[i], ec);
          }
        }
      }
      auto add_props = [&](const Encoded& eo, int occ_base) {
        std::vector<std::pair<int, Val>> conds;
        for (const auto& [name, v] : eo.outputs) {
          if (auto k = parse_prop_key(name)) {
            conds.emplace_back(occ_base + k->occ, v);
          }
        }
        std::sort(conds.begin(), conds.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [occ, v] : conds) {
          auto it = prop_ix.find(occ);
          if (it == prop_ix.end()) {
            continue;
          }
          const auto& pr = res.props[it->second];
          const int w = v.width > 0 ? v.width : 1;
          const cvc5::Term holds = tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, v, w), tm.mkBitVector(static_cast<uint32_t>(w), 0)});
          if (pr.kind == "assume") {
            if (!opts.ignore_assumes && is_unchecked_assume_class(pr.aclass)) {
              env_scope.emplace_back(sm.envs.size(), pr.scope);
              if (is_contract_fact(pr.msg)) {
                sm.after_reset.insert(static_cast<int>(sm.envs.size()));
              }
              sm.envs.push_back(holds);
            }
            continue;  // a checked assume is left out: fewer constraints, still sound
          }
          if (pr.cone_reused || pr.refuted_at >= 0 || is_twin(it->second)) {
            continue;
          }
          Seq_prop sp{holds, {}, pr.kind == "assert_always"};
          sp.name = pr.msg;
          sp.store = store_of[it->second];
          sp.reuse = opts.seq_reuse;
          sp.pdr = opts.pdr;
          sm.props.push_back(std::move(sp));
          asked.push_back(it->second);
        }
      };
      if (ok) {
        add_props(ae, 0);
      }
      for (size_t mi = 0; ok && monitors != nullptr && mi < monitors->size(); ++mi) {
        const Monitor& mon = (*monitors)[mi];
        if (mon.graph == nullptr) {
          continue;
        }
        Io_name_map<Val> msh;
        for (const auto& b : mon.binds) {
          const Io_name_map<Val>& src = b.src == Monitor::Bind::Src::input ? ash : b.src == Monitor::Bind::Src::state ? acur : ae.outputs;
          auto it = src.find(b.key);
          if (b.delay != 0 || it == src.end()) {
            ok = false;
            break;
          }
          msh[b.ident] = it->second;
        }
        if (!ok) {
          break;
        }
        Encoded me = enc.encode(mon.graph, &msh, "ab_m" + std::to_string(mi) + "_", nullptr, nullptr);
        ok = me.ok && me.equalities.empty();
        if (ok) {
          add_props(me, static_cast<int>((mi + 1) * 100000));
        }
      }
      if (ok && !sm.props.empty()) {
        for (size_t pi = 0; pi < sm.props.size(); ++pi) {
          const auto& scope = res.props[asked[pi]].scope;
          for (const auto& [ei, es] : env_scope) {
            if (es.empty() || es == scope) {
              sm.props[pi].envs.push_back(static_cast<int>(ei));
            }
          }
        }
        // Assume consistency over the whole window, per scope (the vacuity check).
        std::vector<std::string> vscopes;
        for (const auto& [ei, es] : env_scope) {
          if (std::find(vscopes.begin(), vscopes.end(), es) == vscopes.end()) {
            vscopes.push_back(es);
          }
        }
        const size_t n_asked = sm.props.size();
        for (const auto& vs : vscopes) {
          Seq_prop vp{tm.mkTrue(), {}, false, 1, -1};
          for (const auto& [ei, es] : env_scope) {
            if (es.empty() || es == vs) {
              vp.envs.push_back(static_cast<int>(ei));
            }
          }
          sm.props.push_back(std::move(vp));
        }
        sm.reset_hold = phase_run ? reset_hold : 0;
        sm.frames = total_cyc;
        sm.pdr_conflicts = opts.pdr_conflicts;
        sm.run_id = opts.reuse_run;
        sm.sec_conflicts = opts.sec_conflicts;
        for (const auto& [name, info] : ins) {  // inputs reported in a trace
          if (!reset_negset.contains(name)) {
            sm.watch.push_back(ash[name].term);
          }
        }
        // ABC's bmc3 is bounded per SAT call by a conflict count (formal.abc_conflicts),
        // so a property it cannot settle still leaves cvc5 its own allowance.
        const auto first = abc_seq_bmc(sm, opts.abc_conflicts);
        int n_clean = 0, n_fail = 0, n_cex = 0;
        for (size_t vi = 0; vi < vscopes.size(); ++vi) {
          const auto& a = first[n_asked + vi];
          if (a.exact && a.frame >= 0) {
            abc_vac_ok.insert(vscopes[vi]);
          }
        }
        // Round 2: a failure that also keeps every assume true to the end is a
        // real counterexample (cvc5's semantics); take its trace from ABC.
        Seq_model cm = sm;
        cm.props.clear();
        std::vector<size_t> cex_of;  // cm.props index -> sm.props index
        auto bin_to_dec = [](std::string_view b) {
          std::string d = "0";
          for (char c : b) {
            int carry = c == '1' ? 1 : 0;
            for (size_t k = d.size(); k-- > 0;) {
              const int v = (d[k] - '0') * 2 + carry;
              d[k] = static_cast<char>('0' + v % 10);
              carry = v / 10;
            }
            if (carry != 0) {
              d.insert(d.begin(), static_cast<char>('0' + carry));
            }
          }
          return d;
        };
        // A trace from ABC (round 2, or a replayed one) makes the property refuted.
        auto take_trace = [&](Prop_result& pr, int at, const std::vector<std::vector<std::string>>& values, const std::vector<std::string>& init) {
          pr.refuted_at = at;
          any_refuted = true;
          ++n_cex;
          if (opts.witness) {
            Witness_trace tr;
            tr.reset_cycles = phase_run ? reset_hold : 0;
            tr.diverge_cycle = at;
            tr.cycles.resize(static_cast<size_t>(at) + 1);
            for (int c = 0; c <= at; ++c) {
              const bool rst = phase_reset || (phase_run && c < reset_hold);
              tr.cycles[static_cast<size_t>(c)].reset_asserted = rst;
              size_t wi = 0;
              for (const auto& [name, info] : ins) {
                std::string val;
                if (auto rit = reset_negset.find(name); rit != reset_negset.end()) {
                  const bool zero_lvl = rst ? rit->second : !rit->second;
                  val = zero_lvl ? std::string{"0"} : bin_to_dec(std::string(static_cast<size_t>(info.w), '1'));
                } else {
                  val = bin_to_dec(values[static_cast<size_t>(c)][wi++]);
                }
                tr.cycles[static_cast<size_t>(c)].inputs.push_back(Witness_in{name, val, info.w});
              }
              auto& in = tr.cycles[static_cast<size_t>(c)].inputs;
              std::sort(in.begin(), in.end(), [](const Witness_in& x, const Witness_in& y) { return x.name < y.name; });
            }
            // The start state: a constant start as it is, a free one as ABC chose it.
            tr.start_known = !init.empty() || sm.regs.empty();
            for (size_t ri = 0; ri < sm.regs.size() && ri < sm_keys.size() && tr.start_known; ++ri) {
              const auto& r = sm.regs[ri];
              std::string val;
              if (!r.init.isNull()) {
                val = r.init.getBitVectorValue(10);
              } else if (ri < init.size() && !init[ri].empty()) {
                val = bin_to_dec(init[ri]);
              } else {
                continue;
              }
              tr.start_regs.push_back(Witness_in{sm_keys[ri], val, static_cast<int>(r.cur.getSort().getBitVectorSize())});
            }
            std::sort(tr.start_regs.begin(), tr.start_regs.end(), [](const Witness_in& x, const Witness_in& y) { return x.name < y.name; });
            pr.trace = std::move(tr);
            pr.witness = witness_string(pr.trace);
          }
        };
        for (size_t pi = 0; pi < n_asked; ++pi) {
          auto& pr = res.props[asked[pi]];
          if (!first[pi].how.empty() && first[pi].how != "pdr") {
            pr.reuse_by = first[pi].how;
          }
          if (first[pi].frame == kSeqClean) {
            pr.abc_proven = true;
            pr.abc_unbounded = first[pi].unbounded;
            ++n_clean;
          } else if (first[pi].frame >= 0 && first[pi].how == "cex" && first[pi].exact && first[pi].values.size() == static_cast<size_t>(first[pi].frame) + 1) {
            ++n_fail;
            take_trace(pr, first[pi].frame, first[pi].values, first[pi].init);  // replayed: no second round
          } else if (first[pi].frame >= 0) {
            pr.abc_first_fail = first[pi].frame;
            ++n_fail;
            if (first[pi].exact) {
              Seq_prop cp = sm.props[pi];
              cp.mode = 2;
              cp.at = first[pi].frame;
              cm.props.push_back(std::move(cp));
              cex_of.push_back(pi);
            }
          }
        }
        if (!cm.props.empty()) {
          const auto second = abc_seq_bmc(cm, opts.abc_conflicts);
          for (size_t ci = 0; ci < cm.props.size(); ++ci) {
            const auto& a = second[ci];
            if (!a.exact || a.frame < 0 || a.values.size() != static_cast<size_t>(cm.props[ci].at) + 1) {
              continue;  // cvc5 checks it from the first failing cycle on
            }
            take_trace(res.props[asked[cex_of[ci]]], cm.props[ci].at, a.values, a.init);
          }
        }
        if (solve_budget_on) {
          solve_spent_ms += now_ms(tabc);  // ABC time comes out of the same total budget
        }
        res.detail += std::format("; abc bmc3 pre-pass: {} of {} proven, {} refuted with a trace, {} left to cvc5 ({} ms)", n_clean, n_asked, n_cex,
                                  n_fail - n_cex, now_ms(tabc));
      }
    }

    // Thread next state (bank flops HOLD through the reset prologue).
    Io_name_map<Val> nstate;
    for (const auto& [name, v] : e.outputs) {
      if (name.rfind("\x01nxt:", 0) == 0) {
        nstate[name.substr(5)] = v;
      }
    }
    if (phase_run && cyc < reset_hold && !bank_hold_keys.empty()) {
      for (const auto& key : bank_hold_keys) {
        if (auto it = state.find(key); it != state.end()) {
          nstate[key] = it->second;
        }
      }
    }
    state = std::move(nstate);
    mem = std::move(e.next_mem);
    reads = std::move(e.next_read);
  }

  // ── P3 mining: harvest candidates → base-prove them; the V3 rung below then
  // Houdini-filters the base survivors into genuine inductive invariants.
  // Sources: (1) solver learned literals over ONE cycle's state symbols mapped
  // back to flop keys; (2) range/equality templates over the registers in the
  // still-Unknown obligations' cones, seeded from one reachable model sample.
  // Every candidate must FIRST pass the base proof — UNSAT of "violated at any
  // checked cycle" inside the live BMC frame (env assumes in force) — before it
  // may even be a step candidate, so a sampled-wrong or garbage candidate can
  // never survive. Mining bills its OWN budget (opts.spec_mining_work), never the
  // run's `timeout`. Term shapes that render to Pyrope become paste-ready; the
  // rest are reported as SMT text only.
  std::vector<cvc5::Term> mined_rep;                       // candidate over rep syms
  std::vector<Verify_result::Mined_invariant> mined_meta;  // parallel metadata
  Io_name_map<Val> rep;                                    // representative frame
  long long mine_spent_ms = 0;
  const long long mine_budget_ms = static_cast<long long>(opts.spec_mining_work) * 1000;
  auto mine_check = [&](const cvc5::Term& t) -> cvc5::Result {
    if (acc != nullptr) {  // --stats: LiveHD counts checks itself (cvc5 exposes none)
      ++acc->checks;
    }
    solver.setOption("reproducible-resource-limit", rlimit_of_ticks(std::max<long long>(1000, mine_budget_ms - mine_spent_ms)));
    const auto tq = livehd::work_clock::now();
    cvc5::Result r = solver.checkSatAssuming(t);
    solver_meter.charge();
    mine_spent_ms += now_ms(tq);
    return r;
  };
  // Rebase a rep-form candidate onto any frame (a per-cycle state map, or the
  // induction rung's free frames). A key the frame lacks makes the candidate
  // unusable there (ok=false) — dropped, never guessed.
  auto subst_to = [&rep](const cvc5::Term& t, const std::vector<std::string>& keys, const Io_name_map<Val>& frame, bool& ok) -> cvc5::Term {
    std::vector<cvc5::Term> olds, news;
    for (const auto& k : keys) {
      auto it = frame.find(k);
      if (it == frame.end() || it->second.width != rep.at(k).width) {
        ok = false;
        return t;
      }
      olds.push_back(rep.at(k).term);
      news.push_back(it->second.term);
    }
    ok = true;
    return olds.empty() ? t : t.substitute(olds, news);
  };
  size_t mined_tried = 0;
  bool any_stuck = false;
  for (const auto& pr : res.props) {
    any_stuck = any_stuck || pr.undecided_at >= 0;
  }
  if (mining_on && !cyc_state.empty() && (any_stuck || opts.mine == "speculative")) {
    for (const auto& [key, v] : cyc_state.back()) {
      rep[key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "mrep_" + key), v.width, v.is_signed};
    }
    // Defining equalities from the asserted set (lhs symbol -> rhs) so support
    // walks can expand through encoder temporaries.
    absl::flat_hash_map<uint64_t, cvc5::Term> mdefs;
    for (const auto& a : asserted) {
      if (a.getKind() == cvc5::Kind::EQUAL && a.getNumChildren() == 2 && a[0].getKind() == cvc5::Kind::CONSTANT) {
        mdefs.emplace(a[0].getId(), a[1]);
      }
    }
    auto state_support = [&](const cvc5::Term& root) {
      absl::flat_hash_set<std::string> keys;
      absl::flat_hash_set<uint64_t> seen;
      std::vector<cvc5::Term> stk{root};
      while (!stk.empty()) {
        cvc5::Term t = stk.back();
        stk.pop_back();
        if (!seen.insert(t.getId()).second) {
          continue;
        }
        if (auto it = sym2key.find(t.getId()); it != sym2key.end()) {
          keys.insert(it->second);
        } else if (auto dt = mdefs.find(t.getId()); dt != mdefs.end()) {
          stk.push_back(dt->second);
        }
        for (const auto& c : t) {
          stk.push_back(c);
        }
      }
      return keys;
    };
    // The pain map: per still-Unknown obligation, the state keys in its cone.
    absl::flat_hash_map<size_t, absl::flat_hash_set<std::string>> stuck_keys;
    for (const auto& [ix, badt] : unknown_bad) {
      stuck_keys[ix] = state_support(badt);
    }
    constexpr size_t kMaxCandidates = 48;
    absl::flat_hash_set<uint64_t> cand_dedup;
    auto add_candidate = [&](const cvc5::Term& over_rep, std::vector<std::string> keys, std::string provenance) {
      if (mined_rep.size() >= kMaxCandidates || !cand_dedup.insert(over_rep.getId()).second) {
        return;
      }
      Verify_result::Mined_invariant m;
      m.smt2 = over_rep.toString();
      m.provenance = std::move(provenance);
      std::sort(keys.begin(), keys.end());
      keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
      for (const auto& [ix, sk] : stuck_keys) {
        for (const auto& k : keys) {
          if (sk.contains(k)) {
            m.targets.push_back(static_cast<int>(ix));
            break;
          }
        }
      }
      std::sort(m.targets.begin(), m.targets.end());
      m.keys = std::move(keys);
      mined_rep.push_back(over_rep);
      mined_meta.push_back(std::move(m));
    };

    // Source 1: learned literals (INPUT vocabulary) whose leaves are the state
    // symbols of ONE cycle (a mixed-cycle literal is a transition fact, not a
    // one-frame invariant; input-referencing literals are not invariants).
    try {
      auto lls = solver.getLearnedLiterals(cvc5::modes::LearnedLitType::INPUT);
      size_t scanned = 0;
      for (const auto& lit : lls) {
        if (++scanned > 512 || mined_rep.size() >= kMaxCandidates) {
          break;
        }
        std::vector<cvc5::Term> olds, news;
        std::vector<std::string> keys;
        int cyc0 = -2;
        bool ok = true;
        absl::flat_hash_set<uint64_t> seen;
        std::vector<cvc5::Term> stk{lit};
        while (!stk.empty() && ok) {
          cvc5::Term t = stk.back();
          stk.pop_back();
          if (!seen.insert(t.getId()).second) {
            continue;
          }
          if (t.getKind() == cvc5::Kind::CONSTANT) {
            auto it = sym2key.find(t.getId());
            if (it == sym2key.end()) {
              ok = false;  // an input / temp symbol: not a state invariant
              break;
            }
            const int c = sym2cyc.at(t.getId());
            if (cyc0 == -2) {
              cyc0 = c;
            } else if (c != cyc0) {
              ok = false;  // mixed cycles: a transition fact
              break;
            }
            if (auto rit = rep.find(it->second); rit != rep.end()) {
              olds.push_back(t);
              news.push_back(rit->second.term);
              keys.push_back(it->second);
            } else {
              ok = false;
            }
          }
          for (const auto& c : t) {
            stk.push_back(c);
          }
        }
        if (!ok || keys.empty()) {
          continue;
        }
        add_candidate(lit.substitute(olds, news), std::move(keys), std::format("learned-literal@cyc{}", cyc0));
      }
    } catch (const std::exception&) {
      // experimental API: mining degrades, never crashes the run
    }

    // Source 2: templates over the stuck obligations' registers, seeded from
    // one reachable model of the live frame (produce-models is armed).
    if (!stuck_keys.empty() && mine_spent_ms < mine_budget_ms) {
      solver.setOption("reproducible-resource-limit", rlimit_of_ticks(std::max<long long>(1000, mine_budget_ms - mine_spent_ms)));
      const auto ts = livehd::work_clock::now();
      if (acc != nullptr) {  // --stats: raw checkSat, not through budget_check/mine_check
        ++acc->checks;
      }
      cvc5::Result smp = solver.checkSat();
      solver_meter.charge();
      mine_spent_ms += now_ms(ts);
      if (smp.isSat()) {
        // Per key, ascend to the MAXIMUM reachable last-cycle value by SAT
        // probing ("can it exceed v?" — resample from the witness model until
        // UNSAT or the round cap). An arbitrary single model would seed useless
        // bounds (the solver loves all-zero inputs); the max seed makes range
        // candidates tight (`count <= 5` for a wrap-at-5 counter), and a
        // window-truncated max just yields a candidate the base/step filters
        // reject — never a wrong emit.
        absl::flat_hash_map<std::string, unsigned long long> sample;
        bool model_live = true;  // a model is queryable right after a SAT check
        auto sample_of = [&](const std::string& key) -> unsigned long long* {
          if (auto it = sample.find(key); it != sample.end()) {
            return &it->second;
          }
          auto st = cyc_state.back().find(key);
          if (st == cyc_state.back().end() || st->second.width > 63) {
            return nullptr;
          }
          unsigned long long v = 0;
          try {
            if (!model_live) {  // the previous key's last probe ended UNSAT
              if (!mine_check(tm.mkBoolean(true)).isSat()) {
                return nullptr;
              }
              model_live = true;
            }
            v = std::strtoull(solver.getValue(st->second.term).getBitVectorValue(10).c_str(), nullptr, 10);
            for (int round = 0; round < 6 && mine_spent_ms < mine_budget_ms; ++round) {
              cvc5::Term gt = tm.mkTerm(cvc5::Kind::BITVECTOR_UGT, {st->second.term, tm.mkBitVector(static_cast<uint32_t>(st->second.width), v)});
              if (!mine_check(gt).isSat()) {
                model_live = false;
                break;
              }
              v = std::strtoull(solver.getValue(st->second.term).getBitVectorValue(10).c_str(), nullptr, 10);
            }
          } catch (const std::exception&) {
            return nullptr;
          }
          sample[key] = v;
          return &sample.at(key);
        };
        absl::flat_hash_set<std::string> pain;  // union of stuck cones, capped
        for (const auto& [ix, sk] : stuck_keys) {
          for (const auto& k : sk) {
            if (pain.size() < 16) {
              pain.insert(k);
            }
          }
        }
        for (const auto& k : pain) {
          const unsigned long long* pv = sample_of(k);
          if (pv == nullptr) {
            continue;
          }
          const auto& rv = rep.at(k);
          const unsigned long long top = rv.width >= 64 ? ~0ULL : ((1ULL << rv.width) - 1);
          auto ule = [&](unsigned long long bound) {
            return tm.mkTerm(cvc5::Kind::BITVECTOR_ULE, {rv.term, tm.mkBitVector(static_cast<uint32_t>(rv.width), bound)});
          };
          if (*pv == 0) {
            add_candidate(tm.mkTerm(cvc5::Kind::EQUAL, {rv.term, tm.mkBitVector(static_cast<uint32_t>(rv.width), 0)}), {k},
                          std::format("template:frozen({})", k));
          }
          if (*pv < top) {
            add_candidate(ule(*pv), {k}, std::format("template:range({} <= {})", k, *pv));
            unsigned long long cap = 1;
            while (cap <= *pv && cap != 0) {
              cap <<= 1;
            }
            if (cap != 0 && cap - 1 > *pv && cap - 1 < top) {
              add_candidate(ule(cap - 1), {k}, std::format("template:range({} <= {})", k, cap - 1));
            }
          }
        }
        // Register-pair equality inside one stuck cone (same width + same sample).
        size_t pairs = 0;
        for (const auto& [ix, sk] : stuck_keys) {
          std::vector<std::string> ks(sk.begin(), sk.end());
          std::sort(ks.begin(), ks.end());
          for (size_t i = 0; i < ks.size() && pairs < 8; ++i) {
            for (size_t j = i + 1; j < ks.size() && pairs < 8; ++j) {
              const auto *va = sample_of(ks[i]), *vb = sample_of(ks[j]);
              if (va == nullptr || vb == nullptr || *va != *vb || rep.at(ks[i]).width != rep.at(ks[j]).width) {
                continue;
              }
              add_candidate(tm.mkTerm(cvc5::Kind::EQUAL, {rep.at(ks[i]).term, rep.at(ks[j]).term}), {ks[i], ks[j]},
                            std::format("template:equal({}, {})", ks[i], ks[j]));
              ++pairs;
            }
          }
        }
      }
    }

    // BASE proof: a candidate must hold at EVERY checked cycle of the run —
    // one query per candidate ("violated at some checked cycle" is UNSAT),
    // discharged in the live frame so the env assumes are in force. A failed
    // or budget-out candidate is dropped outright.
    {
      mined_tried = mined_rep.size();
      std::vector<cvc5::Term> keep_rep;
      std::vector<Verify_result::Mined_invariant> keep_meta;
      for (size_t i = 0; i < mined_rep.size(); ++i) {
        if (mine_spent_ms >= mine_budget_ms) {
          break;
        }
        std::vector<cvc5::Term> viol;
        bool ok = true;
        for (int c = 0; c < static_cast<int>(cyc_state.size()) && ok; ++c) {
          if (phase_run && c < reset_hold) {
            continue;  // invariants are claims about the post-reset run window
          }
          cvc5::Term at = subst_to(mined_rep[i], mined_meta[i].keys, cyc_state[static_cast<size_t>(c)], ok);
          if (ok) {
            viol.push_back(tm.mkTerm(cvc5::Kind::NOT, {at}));
          }
        }
        if (!ok || viol.empty()) {
          continue;
        }
        cvc5::Term bad = viol.size() == 1 ? viol.front() : tm.mkTerm(cvc5::Kind::OR, viol);
        if (mine_check(bad).isUnsat()) {
          keep_rep.push_back(mined_rep[i]);
          keep_meta.push_back(std::move(mined_meta[i]));
        }
      }
      mined_rep = std::move(keep_rep);
      mined_meta = std::move(keep_meta);
    }
  }

  // ── V3 induction rung: upgrade bounded-proven asserts to UNBOUNDED ────────
  // Simultaneous (conjunctive) 1-induction over the still-clean asserts: a
  // free-state step frame (fresh state/memory/input symbols, reset free —
  // weaker but sound), all candidates + env assumes assumed at frame 0, each
  // candidate proven at frame 1; Houdini-drop failures and repeat. At the
  // fixpoint the SURVIVORS' conjunction is inductive and the BMC run above is
  // its base case, so every survivor holds at every cycle of every bound (the
  // sound conjunctive form — rule E; a dropped candidate keeps its bounded
  // verdict). Everything lives under one push/pop so the BMC frame and the
  // final vacuity check are untouched.
  const bool ind_budget_left = !(solve_budget_on && solve_spent_ms >= solve_budget_ms);
  // Mined candidates open the rung on their OWN budget: the mining scenario is
  // exactly a run whose main budget the stuck obligation already exhausted, so
  // gating their step proof on ind_budget_left would make mining structurally
  // dead. Prop upgrades still respect the main budget (cand stays empty).
  const bool mine_budget_left = !mined_rep.empty() && mine_spent_ms < mine_budget_ms;
  if ((!res.props.empty() && ind_budget_left) || mine_budget_left) {
    std::vector<size_t> cand;
    for (size_t i = 0; ind_budget_left && i < res.props.size(); ++i) {
      const auto& pr = res.props[i];
      // Clean bounded-proven asserts AND clean checked assumes (input or
      // internal class) are candidates: a checked assume earns step-frame use
      // only by surviving the same Houdini fixpoint (rule E) — never by fiat.
      if ((pr.kind != "assume" || !is_unchecked_assume_class(pr.aclass)) && pr.refuted_at < 0 && pr.undecided_at < 0 && pr.proven_to >= 0) {
        cand.push_back(i);
      }
    }
    // Induction memo: keyed on the cone keys of the whole candidate set and the
    // time budget. A candidate an earlier run dropped (step counterexample or
    // out of time) is left out: that only loses an all-cycles upgrade, never
    // adds a proof.
    std::string ind_set;
    if (!cand.empty() && mined_rep.empty() && opts.verify_cache_lookup) {
      std::vector<std::string> bases;
      for (size_t ix : cand) {
        const auto& k = res.props[ix].cone_key_any;
        if (k.size() <= 4) {
          bases.clear();
          break;
        }
        bases.push_back(k.substr(0, k.size() - 4));
      }
      if (!bases.empty()) {
        std::sort(bases.begin(), bases.end());
        std::string all = std::format("t={},{};", opts.work_budget, opts.min_work);
        for (const auto& b : bases) {
          all += b + "|";
        }
        ind_set = "pind1:" + std::to_string(std::hash<std::string>{}(all)) + ":";
        if (opts.verify_cache_lookup(ind_set + "done")) {
          std::erase_if(cand, [&](size_t ix) {
            const auto& k = res.props[ix].cone_key_any;
            return opts.verify_cache_lookup(ind_set + "drop:" + k.substr(0, k.size() - 4));
          });
          ind_set.clear();  // already recorded
        }
      }
    }
    // A reused all-cycles proof is already unbounded: nothing to upgrade. Taken
    // out after the memo key, so the key sees the same set every run.
    std::erase_if(cand, [&](size_t ix) { return res.props[ix].cone_reused_any || res.props[ix].abc_unbounded; });
    if (!cand.empty() || mine_budget_left) {
      // Induction gets its own solver unless mined candidates join it: the step
      // frames never read the unroll, and sharing the solver made the first
      // eager check bit-blast every unrolled cycle.
      std::optional<cvc5::Solver> iso;
      if (mined_rep.empty() && !has_mem) {
        iso.emplace(tm);
        iso->setLogic("QF_BV");
        if (opts.work_budget > 0) {
          iso->setOption("tlimit-per", std::to_string(static_cast<long long>(opts.work_budget) * 1000));
        }
        if (opts.compile_resource_limit > 0) {
          iso->setOption("reproducible-resource-limit", std::to_string(opts.compile_resource_limit));
        }
        if (const char* bvs = livehd::debug::env<"LHD_VERIFY_BV_SOLVER">(); bvs != nullptr && *bvs != '\0') {
          iso->setOption("bv-solver", bvs);
        } else {
          iso->setOption("bv-solver", "bitblast");
          iso->setOption("bitblast", "eager");
          iso->setOption("bv-sat-solver", "cadical");
        }
      }
      cvc5::Solver& rs = iso ? *iso : solver;
      auto rung_check = [&](const cvc5::Term& bad, const cvc5::Term& act) -> cvc5::Result {
        if (!iso) {
          return budget_check(bad, act);
        }
        if (acc != nullptr) {
          ++acc->checks;
        }
        if (solve_budget_on) {
          const long long remaining = solve_budget_ms - solve_spent_ms;
          last_check_floored = remaining < min_ms;
          rs.setOption("reproducible-resource-limit", rlimit_of_ticks(std::max<long long>(min_ms, remaining)));
        }
        const auto tq = livehd::work_clock::now();
        cvc5::Result r = check_bad(rs, bad, act);
        charge_side(rs);
        if (solve_budget_on) {
          solve_spent_ms += now_ms(tq);
        }
        return r;
      };
      rs.push();
      // Frame-0 free state; frame-1 state pinned to frame-0's next-state.
      // Step-frame inputs are free EXCEPT the primary resets, which are pinned
      // to their DEASSERTED level in the after_reset phase: the step then
      // quantifies over post-reset free-running
      // states only, upgrading invariants a mid-trace reset would break. The
      // narrowing is disclosed in the run detail below. NOTE: only PRIMARY reset
      // INPUTS are pinned (an environment assumption) — a DERIVED/internal reset
      // (soft reset, functional clear) is left FREE, since pinning a design-
      // controlled reset would drop reachable states and false-prove (unsound).
      auto frame_inputs = [&](int f) {
        Io_name_map<Val> s;
        for (const auto& [name, info] : ins) {
          cvc5::Term t = hold_declared_range(tm, tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(info.w)), "k" + std::to_string(f) + "_" + name), info.w,
                                             info.range);
          if (phase_run) {
            if (auto rit = reset_negset.find(name); rit != reset_negset.end()) {
              const bool drive_zero = !rit->second;  // deasserted: active-low -> all-1, active-high -> 0
              cvc5::Term lvl = drive_zero ? tm.mkBitVector(static_cast<uint32_t>(info.w), 0)
                                          : tm.mkTerm(cvc5::Kind::BITVECTOR_NOT, {tm.mkBitVector(static_cast<uint32_t>(info.w), 0)});
              rs.assertFormula(solver_term(tm.mkTerm(cvc5::Kind::EQUAL, {t, lvl})));
            }
          }
          s[name] = Val{t, info.w, info.sgn};
        }
        return s;
      };
      Io_name_map<Val> fstate, fstate0;
      for (const auto& [key, v] : state) {
        fstate[key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "ks0_" + key), v.width, v.is_signed};
      }
      Io_name_map<cvc5::Term> fmem;
      for (const auto& [key, a] : mem) {
        fmem[key] = tm.mkConst(a.getSort(), "km0_" + key);
      }
      Io_name_map<Val> freads;
      // occ_key -> per-frame cond Val (design + monitor obligations alike).
      absl::flat_hash_map<int, Val> cond_f[2];
      // Per-frame views, so a `past(x, n)` bind reads frame f - n, exactly as
      // the BMC unroll above reads cycle cyc - n.
      Io_name_map<Val> snap_in[2], snap_state[2], snap_out[2];
      bool ind_ok = true;
      for (int f = 0; f < 2 && ind_ok; ++f) {
        Io_name_map<Val> fsh = frame_inputs(f);
        for (const auto& [k, v] : fstate) {
          fsh[k] = v;
        }
        Encoded fe = enc.encode(design, &fsh, "kf" + std::to_string(f) + "_", &fmem, &freads);
        if (!fe.ok) {
          ind_ok = false;  // induction is best-effort: bounded verdicts stand
          break;
        }
        for (const auto& [l, r] : fe.equalities) {
          rs.assertFormula(solver_term(tm.mkTerm(cvc5::Kind::EQUAL, {l, r})));
        }
        snap_in[f] = fsh;
        snap_state[f] = fstate;
        for (const auto& [name, v] : fe.outputs) {
          snap_out[f][name] = v;
        }
        auto collect = [&](const Encoded& eo, int occ_base) {
          for (const auto& [name, v] : eo.outputs) {
            if (auto k = parse_prop_key(name)) {
              cond_f[f].emplace(occ_base + k->occ, v);
            }
          }
        };
        collect(fe, 0);
        for (size_t mi = 0; monitors != nullptr && mi < monitors->size(); ++mi) {
          const Monitor& mon = (*monitors)[mi];
          if (mon.graph == nullptr) {
            continue;
          }
          Io_name_map<Val> msh;
          bool ok = true;
          for (const auto& b : mon.binds) {
            // A `past(x, n)` bind reads frame f - n. Before frame 0 the step has
            // no history, so it reads a FRESH free value: the step must then hold
            // for any history (sound). Reading the current frame instead turned
            // `x == past(x, 1)` into `x == x` and proved it unbounded.
            const int sf = f - b.delay;
            const int vf = sf >= 0 ? sf : f;  // frame whose value (or width) is used
            const Val* v = nullptr;
            if (b.src == Monitor::Bind::Src::state) {
              if (auto it = snap_state[vf].find(b.key); it != snap_state[vf].end()) {
                v = &it->second;
              }
            } else if (b.src == Monitor::Bind::Src::input) {
              if (auto it = snap_in[vf].find(b.key); it != snap_in[vf].end()) {
                v = &it->second;
              }
            } else {
              if (auto it = snap_out[vf].find(b.key); it != snap_out[vf].end()) {
                v = &it->second;
              }
            }
            if (v == nullptr) {
              ok = false;
              break;
            }
            if (sf >= 0) {
              msh[b.ident] = *v;
            } else {
              const uint32_t w = static_cast<uint32_t>(v->width > 0 ? v->width : 1);
              msh[b.ident] = Val{tm.mkConst(tm.mkBitVectorSort(w), std::format("kh{}_m{}_{}_d{}", f, mi, b.ident, b.delay)), v->width, v->is_signed};
            }
          }
          if (!ok) {
            continue;  // best-effort: this monitor's props just stay bounded
          }
          Encoded me = enc.encode(mon.graph, &msh, "kf" + std::to_string(f) + "m" + std::to_string(mi) + "_", nullptr, nullptr);
          if (!me.ok) {
            continue;
          }
          for (const auto& [l, r] : me.equalities) {
            rs.assertFormula(solver_term(tm.mkTerm(cvc5::Kind::EQUAL, {l, r})));
          }
          collect(me, static_cast<int>((mi + 1) * 100000));
        }
        if (f == 0) {  // pin frame-1 state to frame-0's next-state
          if (!mined_rep.empty()) {
            fstate0 = fstate;  // keep frame-0's state map: mined hypotheses bind to it
          }
          Io_name_map<Val> ns;
          for (const auto& [name, v] : fe.outputs) {
            if (name.rfind("\x01nxt:", 0) == 0) {
              cvc5::Term s = tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "ks1_" + name.substr(5));
              rs.assertFormula(solver_term(tm.mkTerm(cvc5::Kind::EQUAL, {s, fit_to(tm, v, v.width)})));
              ns[name.substr(5)] = Val{s, v.width, v.is_signed};
            }
          }
          fstate = std::move(ns);
          fmem = std::move(fe.next_mem);
          freads = std::move(fe.next_read);
        }
      }
      auto truth = [&](const Val& v) {
        const int w = v.width > 0 ? v.width : 1;
        return tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, v, w), tm.mkBitVector(static_cast<uint32_t>(w), 0)});
      };
      if (ind_ok) {
        // UNCHECKED assumes (assume_nocheck) constrain BOTH frames (they hold
        // on every real cycle by fiat). CHECKED assumes (input / internal
        // class) are excluded here — they are Houdini candidates above, never
        // free step hypotheses. Skipped entirely under ignore_assumes (the
        // compile tier does not use design assumes as hypotheses — see the
        // process_props note above).
        for (const auto& [occ_key, ix] : prop_ix) {
          if (opts.ignore_assumes || res.props[ix].kind != "assume" || !is_unchecked_assume_class(res.props[ix].aclass)) {
            continue;
          }
          // Scoped exactly as in the BMC frame: a block's env assume constrains
          // both step frames only while that block's own candidate is on the
          // rung, never a sibling block's.
          const cvc5::Term act = act_of(res.props[ix].scope);
          for (int f = 0; f < 2; ++f) {
            if (auto it = cond_f[f].find(occ_key); it != cond_f[f].end()) {
              cvc5::Term t = truth(it->second);
              rs.assertFormula(solver_term(act.isNull() ? t : tm.mkTerm(cvc5::Kind::IMPLIES, {act, t})));
            }
          }
        }
        // A goal taken as proven at every cycle (from the cone cache, or from
        // ABC) is an invariant of the reachable states: both step frames may
        // assume it, as a cold run's Houdini set assumes it at frame 0. Without
        // this an incremental run proved less than a cold one.
        for (const auto& [occ_key, ix] : prop_ix) {
          const auto& p = res.props[ix];
          if (!(p.cone_reused_any || p.abc_unbounded) || p.refuted_at >= 0 || p.undecided_at >= 0
              || (p.kind == "assume" && (opts.ignore_assumes || is_unchecked_assume_class(p.aclass)))) {
            continue;
          }
          const cvc5::Term act = act_of(p.scope);
          for (int f = 0; f < 2; ++f) {
            if (auto it = cond_f[f].find(occ_key); it != cond_f[f].end()) {
              cvc5::Term t = truth(it->second);
              rs.assertFormula(solver_term(act.isNull() ? t : tm.mkTerm(cvc5::Kind::IMPLIES, {act, t})));
            }
          }
        }
        // Step-vacuity guard: a contradictory free frame would "prove" anything.
        if (acc != nullptr) {  // --stats: raw checkSat, not through budget_check/mine_check
          ++acc->checks;
        }
        cvc5::Result base = rs.checkSat();
        charge_side(rs);
        if (base.isSat()) {
          // Houdini fixpoint over the candidate set.
          std::vector<size_t> alive;
          for (size_t ix : cand) {
            bool have = false;
            for (const auto& [occ_key, pix] : prop_ix) {
              if (pix == ix && cond_f[0].count(occ_key) != 0 && cond_f[1].count(occ_key) != 0) {
                have = true;
              }
            }
            if (have) {
              alive.push_back(ix);
            }
          }
          auto occ_of = [&](size_t ix) {
            for (const auto& [occ_key, pix] : prop_ix) {
              if (pix == ix) {
                return occ_key;
              }
            }
            return -1;
          };
          // Mined base-survivors join the SAME fixpoint (rule E: the joint
          // survivors' conjunction is inductive; the BMC run + their base
          // proofs are its base case). Their checks bill the mining budget.
          std::vector<cvc5::Term> mc_f0(mined_rep.size()), mc_f1(mined_rep.size());
          std::vector<size_t> malive;
          for (size_t i = 0; i < mined_rep.size(); ++i) {
            bool o0 = false, o1 = false;
            cvc5::Term a = subst_to(mined_rep[i], mined_meta[i].keys, fstate0, o0);
            cvc5::Term b = subst_to(mined_rep[i], mined_meta[i].keys, fstate, o1);
            if (o0 && o1) {
              mc_f0[i] = a;
              mc_f1[i] = b;
              malive.push_back(i);
            }
          }
          std::vector<size_t> ind_drops;  // dropped with a real step counterexample
          bool ind_exact = alive.size() == cand.size();
          bool changed = true;
          while (changed && (!alive.empty() || !malive.empty())) {
            changed = false;
            rs.push();
            for (size_t ix : alive) {
              // Hypothesis at frame 0, scoped: block B's candidate may not prop
              // up block C's induction (nor vice versa); design-tier candidates
              // stay unconditional hypotheses for everyone.
              const cvc5::Term hact = act_of(res.props[ix].scope);
              cvc5::Term h = truth(cond_f[0].at(occ_of(ix)));
              rs.assertFormula(solver_term(hact.isNull() ? h : tm.mkTerm(cvc5::Kind::IMPLIES, {hact, h})));
            }
            for (size_t i : malive) {
              rs.assertFormula(solver_term(mc_f0[i]));  // mined hypothesis at frame 0
            }
            // A fact of a contract holds where the `requires` beside it do, so a
            // goal may need another candidate in its own frame. One that passed
            // may be used there: were the survivors not inductive together, the
            // first of them to fail would have failed its own check.
            const bool units = std::ranges::any_of(res.props, [](const Prop_result& p) { return p.scope.starts_with(k_unit_scope); });
            std::vector<size_t> keep;
            std::vector<size_t> again;
            const auto step = [&](size_t ix) {
              const int w = cond_f[1].at(occ_of(ix)).width > 0 ? cond_f[1].at(occ_of(ix)).width : 1;
              cvc5::Term bad = tm.mkTerm(cvc5::Kind::EQUAL, {fit_to(tm, cond_f[1].at(occ_of(ix)), w), tm.mkBitVector(static_cast<uint32_t>(w), 0)});
              // Under the total budget each rung check is floored, so a candidate
              // the solver cannot confirm within the remaining budget is simply
              // dropped (kept only on a definitive UNSAT) — a budget-out only ever
              // loses an unbounded upgrade, never manufactures one.
              const auto trk = livehd::work_clock::now();
              const cvc5::Result sr = rung_check(bad, act_of(res.props[ix].scope));
              res.props[ix].solve_work += now_ms(trk);
              if (!sr.isUnsat()) {
                return false;
              }
              keep.push_back(ix);
              if (units) {
                const cvc5::Term kact = act_of(res.props[ix].scope);
                const cvc5::Term h = truth(cond_f[1].at(occ_of(ix)));
                rs.assertFormula(solver_term(kact.isNull() ? h : tm.mkTerm(cvc5::Kind::IMPLIES, {kact, h})));
              }
              return true;
            };
            for (size_t ix : alive) {
              if (!step(ix)) {
                again.push_back(ix);
              }
            }
            for (size_t before = alive.size(); units && !again.empty() && again.size() < before;) {
              before = again.size();
              std::erase_if(again, step);
            }
            for (size_t ix : again) {
              changed = true;  // dropped: not inductive relative to the set (or out of budget)
              ind_drops.push_back(ix);
            }
            std::vector<size_t> mkeep;
            for (size_t i : malive) {
              if (mine_spent_ms < mine_budget_ms && mine_check(tm.mkTerm(cvc5::Kind::NOT, {mc_f1[i]})).isUnsat()) {
                mkeep.push_back(i);
              } else {
                changed = true;  // dropped: not inductive relative to the set (or out of mining budget)
              }
            }
            rs.pop();
            alive = std::move(keep);
            malive = std::move(mkeep);
          }
          for (size_t ix : alive) {
            res.props[ix].unbounded = true;
          }
          for (size_t i : malive) {
            mined_meta[i].inductive = true;
          }
          if (!ind_set.empty() && ind_exact && opts.verify_cache_store) {
            for (size_t ix : ind_drops) {
              const auto& k = res.props[ix].cone_key_any;
              opts.verify_cache_store(ind_set + "drop:" + k.substr(0, k.size() - 4));
            }
            opts.verify_cache_store(ind_set + "done");
          }
          if ((!alive.empty() || !malive.empty()) && phase_run && !reset_negset.empty()) {
            res.detail += "; induction step holds reset deasserted (unbounded verdicts assume no mid-trace reset)";
          }
        }
      }
      rs.pop();
    }
  }

  // Finalize per-property verdicts. UNCHECKED assumes (assume_nocheck) have no
  // verdict of their own; CHECKED assumes (input/internal class) ride the same
  // ladder as asserts.
  for (auto& pr : res.props) {
    if (pr.kind == "assume") {
      ++res.n_assumes;
      if (is_unchecked_assume_class(pr.aclass)) {
        continue;
      }
    }
    if (pr.abc_unbounded && pr.refuted_at < 0 && pr.undecided_at < 0) {
      pr.unbounded = true;  // ABC: PDR proof, or a reused all-cycles answer
    }
    if (pr.refuted_at >= 0) {
      // A reachable violation is REFUTED-cex even when the design holds free
      // blackbox outputs: the boxed model is the contract (ruling 2026-10-14).
      // cex_free_box (set below) tells the driver the trace may rely on a free
      // box output, which a source-level replay cannot drive.
      pr.verdict = Verdict::Refuted;
    } else if (pr.undecided_at >= 0) {
      pr.verdict = Verdict::Undecided;
    } else if (pr.proven_to >= 0 && !pr.unbounded && budget_frozen.contains(static_cast<size_t>(&pr - res.props.data())) && pr.proven_to < total_cyc - 1) {
      // The total-budget freeze stopped this obligation before the REQUESTED
      // last cycle: a check cut short by the clock is TIMEOUT-budget ("proven to
      // cycle k"), never a PROVEN-bounded at a smaller depth (owner ruling
      // 2026-10-14). Every consumer of the verdict (formal verify, the
      // compile tier) then agrees. proven_to keeps the depth it reached.
      pr.verdict = Verdict::Undecided;
      pr.undecided_at = pr.proven_to + 1;
      pr.undecided_why = std::format(
          "proven to cycle {}; not checked past cycle {}: the formal.work_budget={}s total budget ran out before the requested "
          "cycle {} (raise --set formal.work_budget)",
          pr.proven_to, pr.proven_to, opts.work_budget, total_cyc - 1);
    } else if (pr.proven_to >= 0) {
      pr.verdict = Verdict::Proven;  // BOUNDED: every checked cycle <= proven_to is UNSAT
    }
  }
  // A goal that is the same obligation as an earlier one of this run was not
  // solved: it takes that one's proof. A refuted or open leader leaves it open,
  // since a counterexample would name the leader's values, not its own.
  for (size_t ix = 0; ix < twin_of.size() && ix < res.props.size(); ++ix) {
    if (twin_of[ix] < 0) {
      continue;
    }
    const auto& lead = res.props[static_cast<size_t>(twin_of[ix])];
    auto& pr = res.props[ix];
    pr.twin_of = lead.msg + (lead.instance.empty() ? std::string{} : " [" + lead.instance + "]");
    if (lead.verdict == Verdict::Proven) {
      pr.verdict = Verdict::Proven;
      pr.proven_to = lead.proven_to;
      pr.unbounded = lead.unbounded;
      pr.reuse_by = "twin";
    } else {
      pr.verdict = Verdict::Undecided;
      pr.undecided_at = std::max(0, lead.refuted_at >= 0 ? lead.refuted_at : lead.undecided_at);
      pr.undecided_why = std::format("not solved: the same obligation as {}, which is {}", pr.twin_of, lead.verdict == Verdict::Refuted ? "refuted" : "not proven");
    }
  }

  // Vacuity: contradictory FREE assumes (assume_nocheck) make every proof
  // vacuous. One plain checkSat over the frame + assumes (+ entailed frontier
  // facts — checked-assume facts included — which cannot flip it: they were
  // each proven UNSAT-of-negation under the assertions in force, so only the
  // by-fiat UNCHECKED constraints can ever manufacture a contradiction).
  // Skipped under ignore_assumes — no design assume was asserted, so there is
  // no assume set to be contradictory (the compile tier owns assume
  // consistency).
  // PER SCOPE, because assumes are now per scope: a contradictory formal block
  // voids only its OWN obligations. The design tier is checked with every act
  // free (so no block's assumes bind); if IT is contradictory everything is
  // vacuous, since every scope sits on the design frame.
  absl::flat_hash_map<std::string, int> env_assumes_by_scope;
  if (!opts.ignore_assumes) {
    for (const auto& pr : res.props) {
      if (pr.kind == "assume" && is_unchecked_assume_class(pr.aclass)) {
        ++env_assumes_by_scope[pr.scope];
      }
    }
  }
  if (!env_assumes_by_scope.empty()) {
    // Restore the full per-query limit first: a budget-exhausted run left
    // tlimit-per floored at the 1s straggler value, and an inconclusive vacuity
    // check would spuriously VOID genuine bounded-Proven obligations. This check
    // is not billed against solve_spent_ms, so the full timeout is consistent.
    if (solve_budget_on) {
      solver.setOption("reproducible-resource-limit", rlimit_of_ticks(solve_budget_ms));
    }
    // Deterministic order: the design tier first (it can void everything), then
    // the blocks by name, so the detail string is stable across runs.
    std::vector<std::string> scopes;
    scopes.reserve(env_assumes_by_scope.size());
    for (const auto& [s, n] : env_assumes_by_scope) {
      scopes.push_back(s);
    }
    std::sort(scopes.begin(), scopes.end());
    bool design_tier_vacuous = false;
    for (const auto& scope : scopes) {
      if (design_tier_vacuous) {
        break;  // already voided everything; the per-block answers are moot
      }
      cvc5::Term act = act_of(scope);
      // Vacuity memo: the answer depends only on the assume cones, the setup
      // and the depth, all in the key. Only a consistent (SAT) answer is kept.
      const std::string vkey = vac_base.empty() ? std::string{} : vac_base + scope;
      if (!vkey.empty() && opts.verify_cache_lookup && opts.verify_cache_lookup(vkey)) {
        continue;
      }
      if (abc_vac_ok.contains(scope)) {  // ABC found a trace keeping every assume true
        if (!vkey.empty() && opts.verify_cache_store) {
          opts.verify_cache_store(vkey);
        }
        continue;
      }
      if (acc != nullptr) {  // --stats: raw checkSat, not through budget_check/mine_check
        ++acc->checks;
      }
      cvc5::Result r = act.isNull() ? solver.checkSat() : solver.checkSatAssuming(act);
      solver_meter.charge();
      if (r.isSat() && !vkey.empty() && opts.verify_cache_store) {
        opts.verify_cache_store(vkey);
      }
      bool bad_scope = false;
      std::string why;  // the demoted proofs' reason (Prop_result::undecided_why)
      if (r.isUnsat()) {
        bad_scope = true;
        why = scope.empty() ? std::string{"assume set CONTRADICTORY (all proofs vacuous)"}
                            : std::format("assume set CONTRADICTORY in block '{}' (its proofs vacuous)", scope);
        res.detail += "; " + why;
        res.vacuous = true;
        res.vacuous_scopes.push_back(scope);
      } else if (!r.isSat()) {
        // Conservative: do not report a possibly vacuum-tainted Proven. But an
        // UNDECIDED consistency check is not a contradiction: the demoted proofs
        // carry the check's own cause (a limit stays a TIMEOUT), and the scope
        // is not reported as contradictory.
        bad_scope = true;
        why = (scope.empty() ? std::string{"assume consistency check undecided"} : std::format("assume consistency check for block '{}' undecided", scope))
              + cvc5_undecided_detail(r, opts.work_budget) + "; proofs under it not reported";
        res.detail += "; " + why;
      }
      if (!bad_scope) {
        continue;
      }
      design_tier_vacuous = scope.empty();
      for (auto& pr : res.props) {
        // A contradictory DESIGN tier voids every obligation; a contradictory
        // BLOCK voids only the obligations discharged under it.
        if (!design_tier_vacuous && pr.scope != scope) {
          continue;
        }
        if ((pr.kind != "assume" || !is_unchecked_assume_class(pr.aclass)) && pr.verdict == Verdict::Proven) {
          pr.verdict = Verdict::Undecided;
          pr.unbounded = false;
          pr.undecided_why = why;
        }
      }
    }
  }
  // Store the proofs to the full bound only now: a key holds just the assumes
  // that meet a goal, so a proof that a contradictory assume elsewhere in its
  // scope made vacuous must never be stored (the edit that fixes that assume
  // would not change the goal's key).
  if (opts.verify_cache_store) {
    for (const auto& pr : res.props) {
      if (pr.verdict == Verdict::Proven && !pr.cone_key.empty() && !pr.cone_reused && pr.refuted_at < 0 && pr.undecided_at < 0
          && pr.proven_to == total_cyc - 1) {
        opts.verify_cache_store(std::string{pr.cone_key});  // proven to the full bound
      }
    }
  }

  // R1 Phase 2 — ANTECEDENT vacuity, per obligation. R1 made a property written
  // inside an `if`/`match` arm mean `guard implies cond`; that is the right
  // semantics, but it introduced a new silent failure mode: a guard that can
  // never hold makes the obligation trivially Proven while checking NOTHING.
  // This is the per-obligation counterpart of the per-scope
  // contradictory-assume check above, and it is what SVA tooling reports (the
  // hand-written convention is a companion `cover property (guard)`).
  //
  // THE MEASURE IS A FREE FRAME, NOT THE UNROLLED WINDOW. Asking "was the guard
  // ever true in the cycles we checked?" is the intuitive question and it is
  // WRONG here, because the number of cycles actually run is an artifact of the
  // engine: an inductive proof settles at ONE checked step, so a perfectly live
  // guard like `count == 5` comes out "never true" — and the same design flips
  // answer depending on which strategy wins the ind/bmc race. Measured: bound=10
  // on a counter reported the same 1 checked step as bound=3. So instead we ask
  // the bound-independent, engine-independent question: is this guard
  // satisfiable AT ALL, over free inputs and free state? UNSAT there means the
  // branch is structurally DEAD (`if a > 200 and a < 100`), which is a precise
  // claim with no false positives.
  //   Deliberate non-goal: a guard that is satisfiable in the abstract but
  // UNREACHABLE from reset is also vacuous, and is not reported. Detecting that
  // is a reachability problem, and the only cheap proxy for it is exactly the
  // bounded window this comment rejects.
  //
  // DELIBERATELY NOT the conservative direction the scope check takes: a
  // contradictory assume set makes a proof unsound to RELY on, so an
  // inconclusive answer there must void the verdict. A vacuous antecedent leaves
  // the obligation genuinely TRUE — it just proved nothing interesting — so this
  // never touches `verdict`, and an inconclusive query stays silent rather than
  // accusing. The CLI reports UNKNOWN as a failure.
  //
  // The free frame is also why no env assume applies: the guard is judged on its
  // own logic, so an assume can never make this fire. Conservative direction.
  // A contradictory assume set makes EVERY checkSatAssuming UNSAT, which would
  // stamp `vacuous_guard` on every guarded obligation and blame the user's `if`
  // for what is actually a broken assume set. `res.vacuous` is exactly that
  // condition and the scope check above has just computed it, so skip; and
  // because an UNSAT frame can also arise for reasons that check does not cover,
  // confirm the pushed frame is SAT before believing any UNSAT answer from it.
  // Guard memo: a guard's satisfiability on a free frame depends only on its
  // property's cone, so a "guard can be true" answer is kept per cone key. When
  // every guarded property hits, skip the check (and the full bit-blast its
  // first checkSat would cost on a run that reused every proof).
  auto guard_key
      = [&](const Prop_result& pr) { return pr.cone_key_any.size() > 4 ? "pguard1:" + pr.cone_key_any.substr(0, pr.cone_key_any.size() - 4) : std::string{}; };
  bool guards_known = any_guarded && opts.verify_cache_lookup;
  if (guards_known) {
    for (const auto& [occ, ix] : prop_ix) {
      const auto& pr = res.props[ix];
      if (!pr.guarded || pr.verdict == Verdict::Refuted) {
        continue;
      }
      const auto k = guard_key(pr);
      if (k.empty() || !opts.verify_cache_lookup(k)) {
        guards_known = false;
        break;
      }
    }
  }
  if (any_guarded && !res.vacuous && !guards_known) {
    // A free frame never reads the unroll: give it its own solver, so its first
    // check does not bit-blast every unrolled cycle.
    std::optional<cvc5::Solver> gso;
    if (!has_mem) {
      gso.emplace(tm);
      gso->setLogic("QF_BV");
      if (const char* bvs = livehd::debug::env<"LHD_VERIFY_BV_SOLVER">(); bvs != nullptr && *bvs != '\0') {
        gso->setOption("bv-solver", bvs);
      } else {
        gso->setOption("bv-solver", "bitblast");
        gso->setOption("bitblast", "eager");
        gso->setOption("bv-sat-solver", "cadical");
      }
    }
    cvc5::Solver& gs = gso ? *gso : solver;
    if (solve_budget_on) {
      gs.setOption("reproducible-resource-limit", rlimit_of_ticks(solve_budget_ms));
    } else if (gso && opts.work_budget > 0) {
      gs.setOption("reproducible-resource-limit", rlimit_of_ticks(static_cast<long long>(opts.work_budget) * 1000));
    }
    auto guard_check = [&](const cvc5::Term& t) -> cvc5::Result {
      if (!gso) {
        return budget_check(t);
      }
      const auto tq = livehd::work_clock::now();
      cvc5::Result r = gs.checkSatAssuming(solver_term(t));
      charge_side(gs);
      if (solve_budget_on) {
        solve_spent_ms += now_ms(tq);
      }
      return r;
    };
    // One extra frame with FRESH symbols everywhere — the same shape as the P1
    // classification probe, and appended after every verdict is settled, so it
    // cannot perturb anything already decided.
    Io_name_map<Val> vsh;
    for (const auto& [name, info] : ins) {
      vsh[name] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(info.w)), "vgi_" + name), info.w, info.sgn};
    }
    for (const auto& [key, v] : state) {
      vsh[key] = Val{tm.mkConst(tm.mkBitVectorSort(static_cast<uint32_t>(v.width)), "vgs_" + key), v.width, v.is_signed};
    }
    Io_name_map<cvc5::Term> vmem;
    for (const auto& [key, a] : mem) {
      vmem[key] = tm.mkConst(a.getSort(), "vgm_" + key);
    }
    Io_name_map<Val> vreads;
    Encoded ve = enc.encode(design, &vsh, "vg_", &vmem, &vreads);
    if (ve.ok) {
      // PUSH/POP around the frame. This is the only place in prove_properties
      // that ADDS assertions after the verdicts are settled, and the
      // formal.spec_mining_work diagnosis below calls getTimeoutCoreAssuming — which
      // returns a subset of THE SOLVER'S ASSERTIONS. Leaving a whole extra design
      // frame in the assertion set would let `vg_` equalities show up in a core
      // that is supposed to name the toxic obligations. Popping restores the
      // solver exactly, so the diagnosis is unperturbed no matter where this
      // block sits.
      std::vector<std::pair<int, Val>> vg;
      gs.push();
      for (const auto& [l, r] : ve.equalities) {
        gs.assertFormula(solver_term(tm.mkTerm(cvc5::Kind::EQUAL, {l, r})));
      }
      // Baseline: if the frame itself cannot be satisfied, "guard is UNSAT here"
      // says nothing about the guard. Report nothing rather than accuse.
      if (acc != nullptr) {  // --stats: raw checkSat, not through budget_check/mine_check
        ++acc->checks;
      }
      const bool gs_sat = gs.checkSat().isSat();
      charge_side(gs);
      if (!gs_sat) {
        gs.pop();
        vg.clear();
      }
      // Deterministic order: sort by occ, since `outputs` is a hash map and the
      // detail string below must be stable across runs.
      for (const auto& [name, v] : ve.outputs) {
        if (auto occ = parse_guard_key(name)) {
          vg.emplace_back(*occ, v);
        }
      }
      std::sort(vg.begin(), vg.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
      for (const auto& [occ, gv] : vg) {
        auto pit = prop_ix.find(occ);  // design-tier occ_base is 0
        if (pit == prop_ix.end()) {
          continue;
        }
        auto& pr = res.props[pit->second];
        // A REFUTED obligation demonstrably fired, so its guard is satisfiable by
        // construction — do not pay for a known answer.
        if (pr.verdict == Verdict::Refuted) {
          continue;
        }
        const int gw = gv.width > 0 ? gv.width : 1;
        const cvc5::Term holds = tm.mkTerm(cvc5::Kind::DISTINCT, {fit_to(tm, gv, gw), tm.mkBitVector(static_cast<uint32_t>(gw), 0)});
        // Through budget_check, NOT a raw checkSatAssuming: this is one query
        // per guarded obligation and a hard guard can eat a full timeout each,
        // so bypassing the accounting let a diagnostic sweep silently multiply
        // the run's wall clock and leave the target/actual report understating
        // what was spent. budget_check also applies the min_work floor here.
        const cvc5::Result gr = guard_check(holds);
        if (gr.isUnsat()) {
          pr.vacuous_guard = true;
        } else if (gr.isSat() && opts.verify_cache_store) {
          if (const auto k = guard_key(pr); !k.empty()) {
            opts.verify_cache_store(std::string{k});
          }
        }
      }
      gs.pop();
      int n_vac = 0;
      for (const auto& pr : res.props) {
        n_vac += pr.vacuous_guard ? 1 : 0;
      }
      if (n_vac > 0) {
        res.detail += std::format("; {} obligation(s) VACUOUS (guard can never be true)", n_vac);
      }
    }
  }

  if (has_bbox && any_refuted) {
    // Disclosure, not a demotion: the counterexample is REFUTED-cex under the
    // boxed model; only its replay is limited (Verify_result::cex_free_box).
    res.cex_free_box = true;
    res.detail       += "; counterexample may use free blackbox output(s) (the boxed model is the contract; a "
                        "source-level replay cannot drive them)";
  }
  if (!ranged_ports.empty()) {
    res.detail += declared_range_disclosure(ranged_ports);
  }
  res.detail += "; " + std::to_string(N) + " checked steps" + (reset_hold ? " after " + std::to_string(reset_hold) + " reset-hold" : "")
                + (reset_negset.empty() && opts.phase != "free_toreset" ? "; WARNING no primary reset input found" : "");
  if (split_checks > 0) {
    res.detail += "; case-split " + verify_split.name + " on " + std::to_string(split_checks) + " obligation check(s)";
  }
  // P1 assume disclosure: verdicts are conditional on UNCHECKED assumes; the
  // checked-assume ledger says which claims were actually usable.
  if (!opts.ignore_assumes) {
    int n_unch = 0, n_cp = 0, n_cu = 0, n_cr = 0, n_cd = 0;
    for (const auto& pr : res.props) {
      if (pr.kind != "assume") {
        continue;
      }
      if (is_unchecked_assume_class(pr.aclass)) {
        ++n_unch;
      } else if (pr.verdict == Verdict::Proven) {
        ++n_cp;
      } else if (pr.verdict == Verdict::Refuted && is_candidate_message(pr.msg)) {
        ++n_cd;
      } else if (pr.verdict == Verdict::Refuted) {
        ++n_cr;
      } else {
        ++n_cu;
      }
    }
    if (n_unch > 0) {
      res.detail += "; under " + std::to_string(n_unch) + " UNCHECKED assume(s)";
    }
    if (n_cp + n_cu + n_cr > 0) {
      res.detail += "; checked assume(s): " + std::to_string(n_cp) + " proven (used)";
      if (n_cu > 0) {
        res.detail += ", " + std::to_string(n_cu) + " unproven (NOT used)";
      }
      if (n_cr > 0) {
        res.detail += ", " + std::to_string(n_cr) + " REFUTED";
      }
      if (n_cd > 0) {
        res.detail += ", " + std::to_string(n_cd) + " proposed fact(s) dropped";
      }
    }
  }

  // ── P3 mining finalize: render + report ────────────────────────────────────
  // Shapes made of unsigned compares / equality / and-or over state symbols and
  // constants render to paste-ready Pyrope (`acc.<key>` paths — the formal-block
  // alias convention); anything else ships as SMT text only. Only inductive
  // survivors are reported by default; mine=speculative adds the base-proven
  // candidates the step dropped.
  if (mined_tried > 0) {
    absl::flat_hash_map<uint64_t, std::pair<std::string, bool>> rep2key;  // sym id -> (key, is_signed)
    for (const auto& [k, v] : rep) {
      rep2key[v.term.getId()] = {k, v.is_signed};
    }
    auto key_ok = [](const std::string& k) {
      if (k.empty() || (std::isalpha(static_cast<unsigned char>(k[0])) == 0 && k[0] != '_')) {
        return false;
      }
      for (char c : k) {
        if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '.') {
          return false;
        }
      }
      return true;
    };
    auto ratom = [&](const cvc5::Term& t, std::string& out) {
      if (t.getKind() == cvc5::Kind::CONST_BITVECTOR) {
        out = t.getBitVectorValue(10);
        return true;
      }
      if (auto it = rep2key.find(t.getId()); it != rep2key.end() && !it->second.second && key_ok(it->second.first)) {
        out = "acc." + it->second.first;  // unsigned keys only: BV compares match Pyrope uN compares
        return true;
      }
      return false;
    };
    std::function<bool(const cvc5::Term&, bool, std::string&)> rcmp = [&](const cvc5::Term& t, bool neg, std::string& out) {
      const auto k = t.getKind();
      const char* op = nullptr;
      if (k == cvc5::Kind::NOT) {
        return rcmp(t[0], !neg, out);
      }
      if ((k == cvc5::Kind::AND && !neg) || (k == cvc5::Kind::OR && neg)) {
        std::string parts;
        for (const auto& c : t) {
          std::string p;
          if (!rcmp(c, neg, p)) {
            return false;
          }
          parts += (parts.empty() ? "(" : " and (") + p + ")";
        }
        out = parts;
        return !parts.empty();
      }
      if ((k == cvc5::Kind::OR && !neg) || (k == cvc5::Kind::AND && neg)) {
        std::string parts;
        for (const auto& c : t) {
          std::string p;
          if (!rcmp(c, neg, p)) {
            return false;
          }
          parts += (parts.empty() ? "(" : " or (") + p + ")";
        }
        out = parts;
        return !parts.empty();
      }
      if (k == cvc5::Kind::EQUAL) {
        op = neg ? "!=" : "==";
      } else if (k == cvc5::Kind::DISTINCT) {
        op = neg ? "==" : "!=";
      } else if (k == cvc5::Kind::BITVECTOR_ULE) {
        op = neg ? ">" : "<=";
      } else if (k == cvc5::Kind::BITVECTOR_ULT) {
        op = neg ? ">=" : "<";
      } else if (k == cvc5::Kind::BITVECTOR_UGE) {
        op = neg ? "<" : ">=";
      } else if (k == cvc5::Kind::BITVECTOR_UGT) {
        op = neg ? "<=" : ">";
      } else {
        return false;
      }
      if (t.getNumChildren() != 2) {
        return false;
      }
      std::string a, b;
      if (!ratom(t[0], a) || !ratom(t[1], b)) {
        return false;
      }
      out = a + " " + op + " " + b;
      return true;
    };
    int n_inductive = 0;
    for (size_t i = 0; i < mined_meta.size(); ++i) {
      std::string py;
      if (rcmp(mined_rep[i], false, py)) {
        mined_meta[i].pyrope = py;
      }
      n_inductive += mined_meta[i].inductive ? 1 : 0;
      if (mined_meta[i].inductive || opts.mine == "speculative") {
        res.mined.push_back(mined_meta[i]);
      }
    }
    res.detail += "; mined " + std::to_string(n_inductive) + " inductive invariant(s) of " + std::to_string(mined_tried) + " base candidate(s)";
  }
  // Soft-budget accounting. `timeout` is a TARGET, so the honest report is what
  // was actually spent against it, over how many units, and how many of those
  // ran on the min_work floor (i.e. are the reason for any overrun). Without
  // the actual figure an agent tuning formal.work_budget / the per-unit min_work is
  // guessing: "budget reached" alone never said whether the run then spent 2s or
  // 300s more.
  if (solve_budget_on) {
    int n_units = 0;
    for (const auto& pr : res.props) {
      n_units += (pr.kind == "assume" && is_unchecked_assume_class(pr.aclass)) ? 0 : 1;
    }
    res.budget_target_s = opts.work_budget;
    res.budget_spent_ms = solve_spent_ms;
    res.budget_units = n_units;
    res.budget_floored = static_cast<int>(floored_units.size());
    res.budget_floor_s = opts.min_work;
    if (solve_spent_ms > solve_budget_ms || !floored_units.empty()) {
      res.detail += std::format("; work budget {} target / {}.{:01} actual (work units) over {} unit(s), {} on the {} floor", opts.work_budget,
                                solve_spent_ms / 1000, (solve_spent_ms % 1000) / 100, n_units, floored_units.size(), opts.min_work);
    }
  }
  if (budget_capped) {
    res.detail += "; unproven obligation(s) left at their budget-limited depth";
  }

  // ── Timeout-core diagnosis (formal.spec_mining_work) ───────────────────────────
  // A time-limited run leaves obligations Unknown. Under an INDEPENDENT
  // spec_mining_work budget (never drawn from formal.work_budget), ask cvc5 which SUBSET
  // of the still-open obligations is the toxic core — the ones whose combined
  // constraints actually make the solver time out — so the OUTPUT names the real
  // culprit instead of a flat "N unknown". Diagnostic ONLY: it never changes a
  // verdict. The cvc5 timeout-core API is experimental, so it is best-effort.
  if (opts.spec_mining_work > 0 && !unknown_bad.empty()) {
    std::vector<cvc5::Term> bads;
    std::vector<size_t> bad_ix;
    for (const auto& [ix, t] : unknown_bad) {
      if (ix < res.props.size() && res.props[ix].verdict == Verdict::Undecided) {
        bads.push_back(t);
        bad_ix.push_back(ix);
      }
    }
    if (!bads.empty()) {
      try {
        if (acc != nullptr) {  // --stats: a full solve of its own, counted like a check
          ++acc->checks;
        }
        auto tc = solver.getTimeoutCoreAssuming(bads);
        std::vector<bool> consumed(bads.size(), false);
        std::string names;
        for (const auto& ct : tc.second) {
          for (size_t j = 0; j < bads.size(); ++j) {
            if (!consumed[j] && bads[j] == ct) {
              consumed[j] = true;
              const auto& pr = res.props[bad_ix[j]];
              names += (names.empty() ? "" : ", ") + (pr.loc.empty() ? pr.kind : pr.kind + "@" + pr.loc) + (pr.msg.empty() ? "" : " \"" + pr.msg + "\"");
              res.budget_core.push_back(static_cast<int>(bad_ix[j]));  // structured core (P2 report)
              break;
            }
          }
        }
        // tc.first says WHY the subset is the core: unknown/timeout -> it exhausts
        // the solver (the intended diagnosis); unsat -> the obligations CANNOT be
        // jointly violated (a real unsat core, not a hardness signal); sat is an
        // empty core (names stays empty and is skipped).
        if (!names.empty()) {
          const char* why = tc.first.isUnsat() ? "jointly UNSATISFIABLE (cannot all be violated)" : "jointly exhaust the solver";
          res.detail
              += "; spec_mining_work core (" + std::to_string(tc.second.size()) + "/" + std::to_string(bads.size()) + " obligation(s) " + why + "): " + names;
        }
      } catch (const std::exception& e) {
        res.detail += "; spec_mining_work diagnosis unavailable (" + std::string(e.what()) + ")";
      }
    }
  }

  // Aggregate (aggregate_verify_verdict): Refuted dominates; anything
  // unresolved -> Undecided; else bounded Proven. A design with no assert-kind
  // obligation at all is Proven with nothing_to_check -- REFUTED-vacuous, never
  // a silent full proof (an open or refuted checked assume still decides).
  int n_asserts = 0;
  for (const auto& pr : res.props) {
    n_asserts += pr.kind != "assume" ? 1 : 0;
  }
  if (n_asserts == 0) {
    res.detail += "; no assert/assert_always obligations found";
  }
  // Every obligation that was checked at NO cycle (an unanchored monitor,
  // above) is named once in the run detail too, so the run-level cause is the
  // bound option (REFUTED-unchecked), not an unexplained give-up.
  int n_never = 0;
  for (const auto& pr : res.props) {
    n_never
        += pr.verdict == Verdict::Undecided && pr.proven_to < 0 && pr.refuted_at < 0 && pr.undecided_at < 0 && pr.undecided_why.starts_with("never checked:")
               ? 1
               : 0;
  }
  if (n_never > 0) {
    res.detail += std::format("; {} obligation(s) never checked: history deeper than formal.bound={}", n_never, N);
  }
  (void)any_unknown;  // the per-obligation verdicts already carry it
  aggregate_verify_verdict(res);
  res.elapsed_work = now_ms(t0);
  return res;
} catch (const Use_array_theory&) {
  // A construct outside the exact rewrite must restart the entire solver.
  // Mixing the original arrays with previously expanded entries is unsound.
  return prove_properties_impl(design, opts, sub_lib, monitors, acc, false);
}

static Verify_result prove_properties_unchecked(hhds::Graph* design, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                                                const std::vector<Monitor>* monitors);
static Verify_result prove_properties_dispatch(hhds::Graph* design, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                                               const std::vector<Monitor>* monitors);
// Per-property cone cache, all-cycles tier: runs after prove_properties_impl,
// once `unbounded` is final (the induction ladder sets it after the BMC loop).
static void cone_cache_finish(Verify_result& res, const Lec_options& opts) {
  for (auto& p : res.props) {
    if (p.cone_reused_any) {
      p.unbounded = true;  // the saved proof covers every cycle
      continue;
    }
    if (opts.verify_cache_store && !p.cone_key_any.empty() && p.unbounded && p.refuted_at < 0 && p.undecided_at < 0) {
      opts.verify_cache_store(std::string{p.cone_key_any});
    }
  }
}

Verify_result prove_properties(hhds::Graph* design, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                               const std::vector<Monitor>* monitors) {
  // Out of memory anywhere in this process (the encoder, a solver, the job
  // manager's lease table) is TIMEOUT-memory, never a crash. A forked child
  // never unwinds to here: fork_race turns its escapes into an exit status.
  try {
    return prove_properties_dispatch(design, opts, sub_lib, monitors);
  } catch (const std::bad_alloc& e) {
    Verify_result out;
    out.verdict = Verdict::Undecided;
    out.detail = out_of_memory_detail("the property engine", e.what());
    return out;
  }
}

static Verify_result prove_properties_dispatch(hhds::Graph* design, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                                               const std::vector<Monitor>* monitors) {
  uint64_t units = solver_job_units(design, design, opts.bound, &opts, sub_lib) / 2;
  if (monitors) {
    for (const auto& monitor : *monitors) {
      if (monitor.graph) {
        units += solver_job_units(monitor.graph, monitor.graph, opts.bound, &opts, sub_lib) / 2;
      }
    }
  }
  auto& manager = livehd::Job_manager::global();
  livehd::Job_slot slot;
  if (!manager.owns_slot() && !manager.nested()) {  // nested: the parent's capacity (see prove_equal)
    slot = manager.acquire(livehd::Job_class::formal_arm, units, 0);
    if (!slot) {
      Verify_result result;
      result.verdict = Verdict::Undecided;
      result.detail = "work_budget exhausted while queued for property verification";
      return result;
    }
  }

  if (opts._work_end == livehd::work_clock::time_point{} || opts._isolated_worker) {
    return prove_properties_unchecked(design, opts, sub_lib, monitors);
  }
  auto work = [&](int) {
    Cached_run c;
    auto worker = opts;
    worker._isolated_worker = true;
    if (opts.verify_cache_lookup) {
      worker.verify_cache_lookup = [&](std::string_view key) {
        const bool hit = opts.verify_cache_lookup(key);
        if (hit) {
          c.hits.emplace_back(key);
        }
        return hit;
      };
    }
    if (opts.verify_cache_store) {
      worker.verify_cache_store = [&](std::string key) {
        // Update this process's copied store too, so later strategies can reuse
        // earlier proofs; serialize the traffic for the real parent afterward.
        opts.verify_cache_store(key);
        c.stores.push_back(std::move(key));
      };
    }
    // The shared allowance is absolute on this thread's work_clock: work spent
    // before the engine starts (the forked worker's setup, the racer stall test
    // hook) counts against it. An allowance already gone is TIMEOUT-budget
    // before any obligation, deterministically (the retired wall deadline
    // killed this worker instead).
    if (livehd::work_clock::now() >= worker._work_end) {
      c.r.verdict = Verdict::Undecided;
      c.r.detail = "work_budget exhausted (formal.work_budget, the property proof shared work allowance) before the engine started";
      c.r.elapsed_work = 0;
      return c;
    }
    c.r = prove_properties_unchecked(design, worker, sub_lib, monitors);
    return c;
  };
  auto race = fork_race<Cached_run>(1, work, ser_cached, deser_cached, [](int, const Cached_run&) { return false; }, race_deadline_ms(opts), 0, units);
  if (!race.forked) {
    return prove_properties_unchecked(design, opts, sub_lib, monitors);
  }
  if (!race.done[0]) {
    Verify_result out;
    out.verdict = Verdict::Undecided;
    out.detail = "property proof worker produced no result";
    out.elapsed_work = race.elapsed_ms;
    return out;
  }
  if (!race.death[0].empty()) {
    // The worker died without a result: say what killed it (out of memory is
    // TIMEOUT-memory; anything else an engine crash), never an empty detail.
    Verify_result out;
    out.verdict = Verdict::Undecided;
    out.detail = "property proof worker died: " + race.death[0];
    out.elapsed_work = race.elapsed_ms;
    return out;
  }
  const auto& completed = race.results[0];
  if (opts.verify_cache_lookup) {
    for (const auto& key : completed.hits) {
      (void)opts.verify_cache_lookup(key);
    }
  }
  if (opts.verify_cache_store) {
    for (const auto& key : completed.stores) {
      opts.verify_cache_store(key);
    }
  }
  return completed.r;
}

static Verify_result prove_properties_unchecked(hhds::Graph* design, const Lec_options& opts, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib,
                                                const std::vector<Monitor>* monitors) {
  if (has_activation_loops(design, sub_lib)) {
    hhds::GraphLibrary scratch;
    std::shared_ptr<hhds::Graph> scratch_top;
    std::vector<std::shared_ptr<hhds::Graph>> scratch_graphs;
    if (!build_activation_scratch(design, sub_lib, scratch, scratch_top, scratch_graphs)) {
      Verify_result failure;
      failure.unsupported = true;
      failure.detail = "could not realize activation-capable loop occurrences in private formal scratch state";
      return failure;
    }
    Cvc5_stats acc;
    Verify_result res = prove_properties_impl(scratch_top.get(), opts, sub_lib, monitors, opts.stats ? &acc : nullptr);
    res.cvc5 += acc;
    cone_cache_finish(res, opts);
    return res;
  }

  Cvc5_stats acc;
  Verify_result res = prove_properties_impl(design, opts, sub_lib, monitors, opts.stats ? &acc : nullptr);
  // MERGE, never assign: under engine=auto `res` already carries the forked
  // strategy children's deserialized stats while this process built no Solver.
  res.cvc5 += acc;
  cone_cache_finish(res, opts);
  return res;
}

}  // namespace livehd::lec
