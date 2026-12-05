// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// pass.liberty gensim — read a Liberty file with LiveHD's own reader (no ABC) and emit one LGraph behavioral
// model per cell. A combinational model is a Graph named exactly after the Liberty cell, with its input pins and
// every output pin, each output's `function` lowered to And/Or/EQ0. These resolve the blackbox cell Subs a
// mapped netlist instantiates (pass.abc, pass.usyn tmap) for LEC and simulation.

#include "pass_liberty.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <iterator>
#include <print>
#include <sstream>
#include <string>
#include <vector>

#include "cell.hpp"
#include "clock_function.hpp"
#include "diag.hpp"
#include "dlop.hpp"
#include "graph_library_singleton.hpp"
#include "hhds/graph.hpp"
#include "liberty_dff.hpp"
#include "liberty_text.hpp"
#include "node_util.hpp"

namespace gu = livehd::graph_util;

static Pass_plugin sample("pass_liberty", Pass_liberty::setup);

Pass_liberty::Pass_liberty(const Eprp_var& var) : Pass("pass.liberty", var) {}

void Pass_liberty::setup() {
  Eprp_method m("pass.liberty", "Emit an LGraph behavioral model per combinational Liberty cell (gensim)", &Pass_liberty::gensim);
  m.add_label_optional("files", "Liberty .lib file to read", "");
  m.add_label_optional("out", "output graph_library directory (the --emit-dir lg: slot)", "");
  m.add_label_optional("verbose", "report per-cell modeling", "false");
  register_pass(m);
}

namespace {

bool truthy(std::string_view v) { return v != "false" && v != "0" && v != ""; }

// One product of a sum of products: the inputs in `care` must equal their bit in `value`.
struct Cube {
  uint32_t care = 0, value = 0;
};

// A truth table of `vars` inputs: 2^vars bits, in whole words. Up to six inputs it is one word, repeated over 64 bits.
using Table                   = std::vector<uint64_t>;
constexpr unsigned kSopInputs = 16;  // a wider cell is written as its expression tree
constexpr uint64_t kVar[6]    = {0xaaaaaaaaaaaaaaaaULL,
                                 0xccccccccccccccccULL,
                                 0xf0f0f0f0f0f0f0f0ULL,
                                 0xff00ff00ff00ff00ULL,
                                 0xffff0000ffff0000ULL,
                                 0xffffffff00000000ULL};

// The irredundant sum of products of a function of up to six inputs (Minato-Morreale): a cover of `lower` inside
// `upper`, as cubes and as the table of what they cover.
uint64_t isop(uint64_t lower, uint64_t upper, unsigned vars, Cube prefix, std::vector<Cube>& cubes) {
  if (lower == 0) {
    return 0;
  }
  if (upper == ~uint64_t{0}) {
    cubes.push_back(prefix);
    return ~uint64_t{0};
  }
  const auto low  = [](uint64_t t, unsigned i) { return (t & ~kVar[i]) | ((t & ~kVar[i]) << (1U << i)); };
  const auto high = [](uint64_t t, unsigned i) { return (t & kVar[i]) | ((t & kVar[i]) >> (1U << i)); };
  unsigned   x    = vars;
  while (x-- > 0) {  // the top input either table depends on
    if (low(lower, x) != high(lower, x) || low(upper, x) != high(upper, x)) {
      break;
    }
  }
  const uint64_t l0 = low(lower, x), l1 = high(lower, x), u0 = low(upper, x), u1 = high(upper, x);
  Cube           negative = prefix, positive = prefix;
  negative.care  |= 1U << x;
  positive.care  |= 1U << x;
  positive.value |= 1U << x;
  const auto r0   = isop(l0 & ~u1, u0, x, negative, cubes);
  const auto r1   = isop(l1 & ~u0, u1, x, positive, cubes);
  const auto r2   = isop((l0 & ~r0) | (l1 & ~r1), u0 & u1, x, prefix, cubes);
  return (r0 & ~kVar[x]) | (r1 & kVar[x]) | r2;
}

// The same over a table of several words: the top input splits it in halves.
Table isop(const Table& lower, const Table& upper, unsigned vars, Cube prefix, std::vector<Cube>& cubes) {
  if (vars <= 6) {
    return {isop(lower[0], upper[0], vars, prefix, cubes)};
  }
  if (std::ranges::all_of(lower, [](uint64_t w) { return w == 0; })) {
    return Table(lower.size(), 0);
  }
  if (std::ranges::all_of(upper, [](uint64_t w) { return w == ~uint64_t{0}; })) {
    cubes.push_back(prefix);
    return Table(lower.size(), ~uint64_t{0});
  }
  const auto half = lower.size() / 2;
  const auto x    = vars - 1;
  Table      l0(half), l1(half), both(half), u0(upper.begin(), upper.begin() + half), u1(upper.begin() + half, upper.end());
  for (size_t w = 0; w < half; ++w) {
    l0[w]   = lower[w] & ~u1[w];
    l1[w]   = lower[half + w] & ~u0[w];
    both[w] = u0[w] & u1[w];
  }
  Cube negative = prefix, positive = prefix;
  negative.care  |= 1U << x;
  positive.care  |= 1U << x;
  positive.value |= 1U << x;
  const auto r0   = isop(l0, u0, x, negative, cubes);
  const auto r1   = isop(l1, u1, x, positive, cubes);
  Table      rest(half);
  for (size_t w = 0; w < half; ++w) {
    rest[w] = (lower[w] & ~r0[w]) | (lower[half + w] & ~r1[w]);
  }
  const auto r2 = isop(rest, both, x, prefix, cubes);
  Table      cover(lower.size());
  for (size_t w = 0; w < half; ++w) {
    cover[w]        = r0[w] | r2[w];
    cover[half + w] = r1[w] | r2[w];
  }
  return cover;
}

// The truth table of an expression tree over `vars` inputs (at most kSopInputs).
Table table_of(const livehd::liberty::Function_tree& tree, unsigned vars) {
  using livehd::liberty::Function_node;
  const size_t       words = vars <= 6 ? 1 : size_t{1} << (vars - 6);
  std::vector<Table> value(tree.root + 1);
  for (uint32_t id = 0; id <= tree.root; ++id) {  // an operand precedes its reader
    const auto& node = tree.nodes[id];
    auto&       t    = value[id];
    t.assign(words, 0);
    for (size_t w = 0; w < words; ++w) {
      switch (node.op) {
        case Function_node::Op::zero: break;
        case Function_node::Op::one : t[w] = ~uint64_t{0}; break;
        case Function_node::Op::pin : t[w] = node.a < 6 ? kVar[node.a] : ((w >> (node.a - 6)) & 1U) ? ~uint64_t{0} : 0; break;
        case Function_node::Op::inv : t[w] = ~value[node.a][w]; break;
        case Function_node::Op::and2: t[w] = value[node.a][w] & value[node.b][w]; break;
        case Function_node::Op::or2 : t[w] = value[node.a][w] | value[node.b][w]; break;
        case Function_node::Op::xor2: t[w] = value[node.a][w] ^ value[node.b][w]; break;
      }
    }
  }
  return std::move(value[tree.root]);
}

// Build one cell model graph into `outlib`: every output is its Liberty function over the input pins. Returns
// true if modeled. A function this reader cannot parse leaves the cell without a model (a black box for LEC).
bool model_cell(hhds::GraphLibrary& outlib, const livehd::liberty::Function_cell& cell) {
  using livehd::liberty::Function_node;
  if (outlib.find_io(cell.name)) {
    return false;  // already modeled (dedup across calls)
  }
  std::vector<livehd::liberty::Function_tree> trees;
  for (const auto& [pin, function] : cell.outputs) {
    auto tree = livehd::liberty::function_tree(function, cell.inputs);
    if (!tree) {
      return false;
    }
    trees.push_back(std::move(*tree));
  }
  auto          io  = outlib.create_io(cell.name);
  hhds::Port_id pid = 1;
  for (const auto& p : cell.inputs) {
    io->add_input(p, pid++);
    io->set_bits(p, 1);
    io->set_unsign(p, true);
  }
  for (const auto& [name, function] : cell.outputs) {
    io->add_output(name, pid++);
    io->set_bits(name, 1);
    io->set_unsign(name, true);
  }

  auto body = io->create_graph();

  auto one_bit = [&](hhds::Pin_class d) {
    gu::set_bits(d, 1);
    gu::set_unsign(d);
    return d;
  };
  auto constant = [&](int value) { return gu::create_const(*body, *Dlop::create_integer(value)); };
  // The logical inverse of a one-bit pin: EQ(a, 0), not Not(a) (the complement of an unbounded integer is -1 or -2, nonzero for
  // every 0/1 input, so once the model is inlined next to a latch or a mux that reads it as a condition it would be constant).
  auto inv      = [&](hhds::Pin_class a) {
    auto n = gu::create_typed_node(*body, Ntype_op::EQ);
    gu::setup_sink_pid(n, 0).connect_driver(a);
    gu::setup_sink_pid(n, 0).connect_driver(constant(0));
    return one_bit(n.create_driver_pin(0));
  };
  auto reduce = [&](const std::vector<hhds::Pin_class>& ins, Ntype_op op) -> hhds::Pin_class {
    if (ins.empty()) {
      return constant(op == Ntype_op::And ? 1 : 0);
    }
    if (ins.size() == 1) {
      return ins[0];
    }
    auto n = gu::create_typed_node(*body, op);
    for (const auto& d : ins) {
      d.connect_sink(gu::setup_sink_pid(n, 0));
    }
    return one_bit(n.create_driver_pin(0));
  };

  // An irredundant sum of products, each product an And of pins and inverted pins. The cover is the on-set's, or
  // the off-set's when that has fewer products (it is then inverted), so a NAND2 is EQ(And(A, B), 0). This is the
  // shape the models always had (it was ABC's SOP of the gate), and the clock-gate recognizers of the LEC read it
  // (graph/latch_contract.cpp), so it is kept.
  auto sum_of_products = [&](const Table& truth) -> hhds::Pin_class {
    const auto        inputs = static_cast<unsigned>(cell.inputs.size());
    std::vector<Cube> on, off;
    Table             inverse(truth.size());
    for (size_t w = 0; w < truth.size(); ++w) {
      inverse[w] = ~truth[w];
    }
    isop(truth, truth, inputs, {}, on);
    isop(inverse, inverse, inputs, {}, off);
    const bool                   complement = on.empty() || (!off.empty() && off.size() < on.size());
    std::vector<hhds::Pin_class> products;
    for (const auto& cube : complement ? off : on) {
      std::vector<hhds::Pin_class> lits;
      for (unsigned k = 0; k < inputs; ++k) {
        if ((cube.care >> k) & 1U) {
          auto ipin = body->get_input_pin(cell.inputs[k]);
          lits.push_back(((cube.value >> k) & 1U) ? ipin : inv(ipin));
        }
      }
      products.push_back(reduce(lits, Ntype_op::And));  // no literal: the constant 1
    }
    auto f = reduce(products, Ntype_op::Or);
    return complement ? inv(f) : f;
  };

  for (size_t out = 0; out < trees.size(); ++out) {
    if (cell.inputs.size() <= kSopInputs) {
      sum_of_products(table_of(trees[out], static_cast<unsigned>(cell.inputs.size())))
          .connect_sink(body->get_output_pin(cell.outputs[out].first));
      continue;
    }
    // Too wide for a table: the function as it is written.
    const auto&       tree = trees[out];
    std::vector<bool> used(tree.nodes.size(), false);
    used[tree.root] = true;
    for (auto id = tree.nodes.size(); id-- > 0;) {  // an operand precedes its reader
      if (!used[id]) {
        continue;
      }
      const auto& node = tree.nodes[id];
      if (node.op == Function_node::Op::inv || node.op >= Function_node::Op::and2) {
        used[node.a] = true;
      }
      if (node.op >= Function_node::Op::and2) {
        used[node.b] = true;
      }
    }
    std::vector<hhds::Pin_class> value(tree.nodes.size());
    for (size_t id = 0; id < tree.nodes.size(); ++id) {
      if (!used[id]) {
        continue;
      }
      const auto& node = tree.nodes[id];
      switch (node.op) {
        case Function_node::Op::zero: value[id] = constant(0); break;
        case Function_node::Op::one : value[id] = constant(1); break;
        case Function_node::Op::pin : value[id] = body->get_input_pin(cell.inputs[node.a]); break;
        case Function_node::Op::inv : value[id] = inv(value[node.a]); break;
        case Function_node::Op::and2: value[id] = reduce({value[node.a], value[node.b]}, Ntype_op::And); break;
        case Function_node::Op::or2 : value[id] = reduce({value[node.a], value[node.b]}, Ntype_op::Or); break;
        case Function_node::Op::xor2:  // a one-bit XOR from the operators the other models use
          value[id] = reduce({reduce({value[node.a], inv(value[node.b])}, Ntype_op::And),
                              reduce({inv(value[node.a]), value[node.b]}, Ntype_op::And)},
                             Ntype_op::Or);
          break;
      }
    }
    value[tree.root].connect_sink(body->get_output_pin(cell.outputs[out].first));
  }
  body->commit();
  return true;
}

// A well-formed Liberty file's first non-comment token is `library`; check that cheaply (skipping leading
// whitespace and /* */ + // comments) so a file that is not a library gets a diagnostic instead of an empty
// model library. Returns "" if OK, else a reason.
std::string liberty_prevalidate(const std::string& files) {
  std::stringstream ss(files);
  std::string       path;
  while (ss >> path) {
    // Only the head: the first token decides, and a library can be gigabytes.
    constexpr size_t head = size_t{1} << 20;
    const auto       text = livehd::liberty::read_liberty_file(path, head);  // a .gz library decompressed
    if (!text) {
      continue;  // a genuinely missing file is reported on the open path
    }
    const std::string& body = *text;
    size_t             i    = 0;
    for (;;) {  // skip whitespace + comments
      while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) {
        ++i;
      }
      if (i + 1 < body.size() && body[i] == '/' && body[i + 1] == '*') {
        i += 2;
        while (i + 1 < body.size() && !(body[i] == '*' && body[i + 1] == '/')) {
          ++i;
        }
        i += 2;
      } else if (i + 1 < body.size() && body[i] == '/' && body[i + 1] == '/') {
        while (i < body.size() && body[i] != '\n') {
          ++i;
        }
      } else {
        break;
      }
    }
    if (body.size() == head && i + 7 > body.size()) {
      continue;  // a megabyte of leading comments: the head cannot tell, the scan reads the file
    }
    if (i >= body.size() || body.compare(i, 7, "library") != 0) {
      return std::format("'{}' is not a Liberty library (expected a 'library(...)' header)", path);
    }
  }
  return {};
}

}  // namespace

void Pass_liberty::gensim(Eprp_var& var) {
  auto files   = std::string{var.get("files", "")};
  auto out     = std::string{var.get("out", "")};
  bool verbose = truthy(var.get("verbose", "false"));

  if (files.empty()) {
    livehd::diag::err("pass.liberty", "no-file", "unsupported")
        .msg("pass.liberty gensim needs a Liberty .lib file argument")
        .fatal();
    return;
  }
  if (out.empty()) {
    livehd::diag::err("pass.liberty", "no-out", "unsupported")
        .msg("pass.liberty gensim needs --emit-dir lg:DIR for the model library")
        .fatal();
    return;
  }
  if (auto why = liberty_prevalidate(files); !why.empty()) {
    livehd::diag::err("pass.liberty", "bad-lib", "io").msg("pass.liberty: {}", why).fatal();
    return;
  }

  std::stringstream list(files);
  std::vector<livehd::liberty::Function_cell> function_cells;
  for (std::string path; list >> path;) {
    auto cells = livehd::liberty::scan_function_cells(path);
    if (!cells) {
      livehd::diag::err("pass.liberty", "read-lib", "io")
          .msg("could not read a complete Liberty library from '{}'", path)
          .fatal();
      return;
    }
    function_cells.insert(function_cells.end(), std::make_move_iterator(cells->begin()), std::make_move_iterator(cells->end()));
  }

  auto& outlib  = livehd::Hhds_graph_library::instance(out);
  int   modeled = 0;
  int   skipped = 0;
  // Physical tie cells first, with all their outputs (conb has two).
  for (const auto& cell : livehd::liberty::scan_constant_cells(files)) {
    if (outlib.find_io(cell.name)) {
      continue;
    }
    auto          io  = outlib.create_io(cell.name);
    hhds::Port_id pid = 1;
    for (const auto& [name, value] : cell.outputs) {
      (void)value;
      io->add_output(name, pid++);
      io->set_bits(name, 1);
      io->set_unsign(name, true);
    }
    auto body = io->create_graph();
    for (const auto& [name, value] : cell.outputs) {
      auto pin = gu::create_const(*body, *Dlop::create_integer(value ? 1 : 0));
      body->get_output_pin(name).connect_driver(pin);
    }
    ++modeled;
  }
  // The two tie cells every mapped netlist may instantiate whatever the library has (ABC's built-in `_const0_` and
  // `_const1_`, output `z`; the native mapper uses the same names).
  for (const auto& [name, value] : {
           std::pair<const char*, int>{"_const0_", 0},
           {"_const1_", 1}
  }) {
    if (outlib.find_io(name)) {
      continue;
    }
    auto io = outlib.create_io(name);
    io->add_output("z", 1);
    io->set_bits("z", 1);
    io->set_unsign("z", true);
    auto body = io->create_graph();
    body->get_output_pin("z").connect_driver(gu::create_const(*body, *Dlop::create_integer(value)));
    body->commit();
    ++modeled;
  }
  for (const auto& cell : function_cells) {
    if (model_cell(outlib, cell)) {
      ++modeled;
    } else {
      ++skipped;
    }
  }

  // The loop above models combinational cells only. Scan the Liberty text for the plain posedge D-flop pass.abc
  // picks and emit a `q = Flop(clk, d)` model -- `Flop(Not(d))` for a QN cell,
  // the state IS the pin (see emit_dff_model) -- so its mapped-DFF Subs resolve
  // for LEC/sim. The whole drive ladder is modeled: pass.abc instantiates any
  // rung by Q-net fanout (DFFHQNx1/x2/x3 on ASAP7), and an unmodeled rung would
  // leave the LEC a blackbox. So are the asynchronous clear/preset cells
  // pass.abc maps async-reset registers onto (Flop with async reset_pin), and
  // the transparent data-latch cells it maps level-sensitive latches onto
  // (Latch(din, enable), see emit_dff_model).
  const auto dff_sel = livehd::liberty::resolve_dff_cells(files);
  // The integrated clock-gate cells pass.abc maps latch+AND clock gates onto
  // (statetable cells): Latch(!CLK, en|test) & CLK.
  for (const auto& icg : dff_sel.icg_ladder) {
    livehd::liberty::emit_icg_model(outlib, icg);
    ++modeled;
    if (verbose) {
      std::print("[pass.liberty] gensim: ICG model '{}' ({} = {} & latch(!{}, {}{}{}), area={})\n",
                 icg.name,
                 icg.out_pin,
                 icg.clk_pin,
                 icg.clk_pin,
                 icg.en_pin,
                 icg.test_pin.empty() ? "" : " | ",
                 icg.test_pin,
                 icg.area);
    }
  }
  // The ladder is what the mapper picks; a design may still instantiate any
  // other recognized gate by name (`sky130_fd_sc_hd__sdlclkp_1`, with its test
  // enable, under compile.slang.liberty_cells). Model those too, or the LEC
  // sees a body-less ICG instance and cannot encode the registers it clocks.
  for (const auto& icg : livehd::liberty::scan_icg_cells(files)) {
    if (outlib.find_io(icg.name)) {
      continue;
    }
    livehd::liberty::emit_icg_model(outlib, icg);
    ++modeled;
  }
  for (const auto& dff : livehd::liberty::selection_cells(dff_sel)) {
    livehd::liberty::emit_dff_model(outlib, dff);
    ++modeled;
    if (verbose) {
      std::print("[pass.liberty] gensim: {} model '{}' (d={}, {}={}{}, {}={}{}{}{}, area={})\n",
                 dff.latch ? "latch" : "DFF",
                 dff.name,
                 dff.d_pin,
                 dff.latch ? "enable" : "clk",
                 dff.latch && dff.en_low ? "!" : "",
                 dff.clk_pin,
                 dff.q_inverted ? "qn" : "q",
                 dff.q_pin,
                 dff.q_inverted ? " = Flop(Not(d))" : "",
                 dff.reset0_pin.empty() ? "" : std::format(", async 0<-{}{}", dff.reset0_low ? "!" : "", dff.reset0_pin),
                 dff.reset1_pin.empty() ? "" : std::format(", async 1<-{}{}", dff.reset1_low ? "!" : "", dff.reset1_pin),
                 dff.area);
    }
  }
  if (verbose) {
    std::print("[pass.liberty] gensim: {} cells modeled, {} skipped from '{}'\n", modeled, skipped, files);
  }
}
