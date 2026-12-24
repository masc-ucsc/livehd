// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Compares the optimizers of the AND form of a region: the ones of LiveHD and the ones of ABC start from the same
// logic, every result is proven equal to it, and the BSYN mapper covers all of them. The `none` row is the control: it
// takes the same route and changes nothing. README.md has the commands.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <print>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "and_rewrite.hpp"
#include "backseed.hpp"
#include "lnet_blif.hpp"
#include "mapper.hpp"
#include "match_library.hpp"

// clang-format off
extern "C" {
#include "base/abc/abc.h"
#include "base/main/main.h"
#include "base/cmd/cmd.h"
#include "aig/gia/gia.h"
#include "proof/cec/cec.h"
void Cec4_ManSetParams(Cec_ParFra_t* options);
int Cec4_ManPerformSweeping(Gia_Man_t* miter, Cec_ParFra_t* options, Gia_Man_t** swept, int only_simulate);
}
// clang-format on

namespace {
using livehd::synth::Lnet;
using livehd::xag::Budget;
using livehd::xag::Id;
using livehd::xag::Residual_result;
using livehd::xag::Xag;
using livehd::xag::Xsignal;
using Roots = std::span<const Xsignal>;

// One ABC frame per thread.
class Session {
public:
  Session() : previous(Abc_FrameReadGlobalFrame()), frame(Abc_FrameCreate()) {
    if (!frame) {
      throw std::runtime_error("cannot start an ABC session");
    }
    Abc_FrameEnter(frame);
  }
  ~Session() {
    Abc_FrameLeave(previous);
    Abc_FrameDestroy(frame);
  }
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  void run(const std::string& commands) const {
    if (Cmd_CommandExecute(frame, commands.c_str()) != 0) {
      throw std::runtime_error("ABC refused: " + commands);
    }
  }
  [[nodiscard]] Abc_Frame_t* get() const { return frame; }

private:
  Abc_Frame_t* previous;
  Abc_Frame_t* frame;
};

Lnet read_logic(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    throw std::runtime_error("cannot open " + path);
  }
  try {
    return livehd::synth::read_blif(in);
  } catch (const std::runtime_error& e) {
    throw std::runtime_error(path + ": " + e.what());
  }
}

Gia_Man_t* to_gia(const Xag& g, Roots roots) {
  auto* gia = Gia_ManStart(static_cast<int>(g.size() + roots.size() + 1));
  gia->pName = Abc_UtilStrsav(const_cast<char*>("region"));
  std::vector<int> literal(g.size());
  const auto edge = [&](Xsignal x) { return literal[x.id] ^ static_cast<int>(x.inverted); };
  for (Id id = 1; id < g.size(); ++id) {
    const auto& n = g.node(id);
    if (n.kind == Xag::Kind::xor_gate) {
      throw std::logic_error("an XOR node in an AND form");
    }
    literal[id] = n.kind == Xag::Kind::source ? Gia_ManAppendCi(gia) : Gia_ManAppendAnd(gia, edge(n.inputs[0]), edge(n.inputs[1]));
  }
  for (const auto root : roots) {
    Gia_ManAppendCo(gia, edge(root));
  }
  return gia;
}

// The sources take the names and the levels that `like` gives them.
livehd::xag::Residual_network from_gia(Gia_Man_t* gia, const Xag& like) {
  livehd::xag::Residual_network out;
  std::vector<Xsignal> signals(static_cast<size_t>(Gia_ManObjNum(gia)));
  Gia_Obj_t* obj = nullptr;
  int i = 0;
  Gia_ManForEachCi(gia, obj, i) { signals[Gia_ObjId(gia, obj)] = out.graph.input(like.input_names().at(i), like.node(static_cast<Id>(i) + 1).level); }
  const auto edge = [&](int id, int inverted) { return inverted ? ~signals[id] : signals[id]; };
  Gia_ManForEachAnd(gia, obj, i) {
    signals[i] = out.graph.land(edge(Gia_ObjFaninId0(obj, i), Gia_ObjFaninC0(obj)), edge(Gia_ObjFaninId1(obj, i), Gia_ObjFaninC1(obj)));
  }
  Gia_ManForEachCo(gia, obj, i) { out.outputs.push_back(edge(Gia_ObjFaninId0p(gia, obj), Gia_ObjFaninC0(obj))); }
  return out;
}

Residual_result run_abc(const Session& abc, const std::string& commands, const Xag& g, Roots roots) {
  Residual_result out;
  Abc_FrameUpdateGia(abc.get(), to_gia(g, roots));
  abc.run("&put; " + commands + "; strash; &get -n");
  out.network = from_gia(Abc_FrameReadGia(abc.get()), g);
  out.status = livehd::xag::Status::feasible;
  return out;
}

enum class Proof { proven, different, undecided };
// Looks for equal nodes in both graphs, with a fixed effort for each of them, so a pair that is too hard ends as
// undecided. This engine of ABC also gets through multipliers, where its default one can run for hours.
Proof prove(const Xag& a, Roots a_roots, const Xag& b, Roots b_roots) {
  if (a_roots.size() != b_roots.size() || a.input_names() != b.input_names()) {
    throw std::runtime_error("optimizer changed the region boundary");
  }
  const auto stop = [](Gia_Man_t* gia) { Gia_ManStop(gia); };
  using Gia = std::unique_ptr<Gia_Man_t, decltype(stop)>;
  const Gia left(to_gia(a, a_roots)), right(to_gia(b, b_roots));
  const Gia miter(Gia_ManMiter(left.get(), right.get(), 0, 0, 0, 0, 0));  // an XOR for each pair of outputs
  Cec_ParFra_t options;
  Cec4_ManSetParams(&options);
  options.nBTLimit = 1000;
  options.fCheckMiter = 1;
  Gia_Man_t* reduced = nullptr;
  const bool no_difference = Cec4_ManPerformSweeping(miter.get(), &options, &reduced, 0) != 0;
  const Gia swept(reduced);
  if (!no_difference) {
    return Proof::different;
  }
  if (!swept || Gia_ManCoNum(swept.get()) != static_cast<int>(a_roots.size())) {
    return Proof::undecided;
  }
  const auto zero = [&](int i) { return Gia_ManPoIsConst0(swept.get(), i) != 0; };
  const bool equal = std::ranges::all_of(std::views::iota(0, Gia_ManCoNum(swept.get())), zero);
  return equal ? Proof::proven : Proof::undecided;
}

struct Size {
  uint64_t ands = 0;
  uint32_t levels = 0;
};
Size size_of(const Xag& g, Roots roots) {
  Size out;
  std::vector<bool> live(g.size());
  for (const auto root : roots) {
    live[root.id] = true;
    out.levels = std::max(out.levels, g.node(root.id).level);
  }
  for (auto id = static_cast<Id>(g.size() - 1); id > 0; --id) {
    if (const auto& n = g.node(id); live[id] && n.kind != Xag::Kind::source) {
      ++out.ands;
      live[n.inputs[0].id] = live[n.inputs[1].id] = true;
    }
  }
  return out;
}

livehd::tmap::Subject subject_of(const Xag& g, Roots roots) {
  livehd::tmap::Subject out;
  std::vector<uint32_t> literal(g.size());
  const auto edge = [&](Xsignal x) { return literal[x.id] ^ static_cast<uint32_t>(x.inverted); };
  for (Id id = 1; id < g.size(); ++id) {
    const auto& n = g.node(id);
    literal[id] = n.kind == Xag::Kind::source ? out.add_source() : out.add_and(edge(n.inputs[0]), edge(n.inputs[1]));
  }
  for (const auto root : roots) {
    out.outputs.push_back(edge(root));
  }
  return out;
}

struct Cover {
  double area = 0, delay = 0;
};
struct Row {
  Size size;
  double seconds = 0;
  Proof proof = Proof::undecided;
  std::vector<Cover> alone, mixed;  // one per period
};

struct Setup {
  std::shared_ptr<const livehd::tmap::Match_library> library;
  std::vector<std::string> methods;
  std::vector<double> periods;  // 0: as fast as the cover can be; infinity: area alone
};

double thread_seconds() {
  timespec now{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
  return static_cast<double>(now.tv_sec) + 1e-9 * static_cast<double>(now.tv_nsec);
}

Residual_result optimize(const Session& abc, const std::string& method, const Xag& g, Roots roots, Budget& work) {
  if (method == "none") {
    Residual_result same;
    same.status = livehd::xag::Status::feasible;
    same.network = livehd::xag::Residual_network{
        g, {roots.begin(), roots.end()},
         0
    };
    return same;
  }
  if (method == "sweep") {
    return livehd::bsyn::optimize_ands(g, roots, work);
  }
  if (method == "own" || method == "shallow") {
    return livehd::xag::rewrite_ands(g, roots, {.keep_depth = method == "shallow"}, work);
  }
  if (method == "dc2") {
    return run_abc(abc, "dc2", g, roots);
  }
  if (method == "dch") {
    return run_abc(abc, "&get -n; &dch -f; &st; &put", g, roots);  // &st drops the choices
  }
  throw std::invalid_argument("unknown method " + method);
}

struct Region {
  uint64_t original_ands;
  std::vector<Row> rows;
};

Region compare(const Session& abc, const Setup& setup, const std::string& path) {
  const auto net = read_logic(path);
  if (net.outputs().empty()) {
    throw std::runtime_error(path + ": region has no outputs to compare");
  }
  Budget work{livehd::xag::unlimited_work};
  std::string reason;
  // The seed that BSYN builds for a region with its default options.
  const auto seed = livehd::bsyn::build_backseed(net, {}, setup.library->maps_xor(), "balanced", work, reason, livehd::xag::Chain_prefix::brent);
  if (!seed) {
    throw std::runtime_error(path + ": " + reason);
  }
  std::vector<Xsignal> outputs;
  for (const auto& o : seed->region.logic.outputs) {
    outputs.push_back(o.signal);
  }
  const auto start = livehd::xag::expand_xors(seed->region.logic.graph, outputs, 1U << 30, work);
  if (!start) {
    throw std::runtime_error(path + ": cannot expand the input graph");
  }
  const auto cover = [&](const livehd::tmap::Subject& subject) {
    std::vector<Cover> out;
    for (const auto period : setup.periods) {
      livehd::tmap::Map_options options;
      options.max_fanout = 16;
      options.size = setup.library->timed();
      options.peephole = true;
      options.target = std::isinf(period) ? 1e12 : period;
      const auto mapped = livehd::tmap::map(subject, *setup.library, options);
      if (!mapped.ok) {
        throw std::runtime_error(path + ": " + mapped.reason);
      }
      out.push_back({mapped.stats.area, mapped.stats.delay});
    }
    return out;
  };
  Region region{size_of(start->graph, start->outputs).ands, {}};
  for (const auto& method : setup.methods) {
    auto& row = region.rows.emplace_back();
    const auto before = thread_seconds();
    const auto result = optimize(abc, method, start->graph, start->outputs, work);
    row.seconds = thread_seconds() - before;
    if (!result.network) {
      throw std::runtime_error(std::format("{}: {} gave no result: {}", path, method, result.reason));
    }
    const auto& [graph, roots, cost] = *result.network;
    row.size = size_of(graph, roots);
    row.proof = prove(start->graph, start->outputs, graph, roots);
    const auto mixed = livehd::bsyn::mix_topologies(*seed, work, reason, [&](const Xag&, Roots, Budget&) { return result; });
    row.alone = cover(subject_of(graph, roots));
    row.mixed = cover(mixed ? mixed->subject : seed->subject);
  }
  return region;
}

std::string period_name(double period) { return std::isinf(period) ? "area" : period == 0 ? "fastest" : std::format("{:g}", period); }

void print_table(const Setup& setup, const std::vector<Region>& regions) {
  std::print("{:8s} {:>9s} {:>8s} {:>7s} {:>8s} {:>10s}", "method", "ands", "of none", "levels", "seconds", "proven");
  for (const std::string_view form : {"alone", "mixed"}) {
    for (const auto period : setup.periods) {
      std::print(" | {:>12s} {:>9s}", std::format("{}:{}", form, period_name(period)), "slowest");
    }
  }
  std::print("\n");
  uint64_t control = 0;
  for (const auto& region : regions) {
    control += region.original_ands;
  }
  for (size_t m = 0; m < setup.methods.size(); ++m) {
    Size size;
    double seconds = 0;
    size_t proven = 0;
    std::vector<Cover> covers(2 * setup.periods.size());
    for (const auto& region : regions) {
      const auto& row = region.rows[m];
      size.ands += row.size.ands;
      size.levels = std::max(size.levels, row.size.levels);
      seconds += row.seconds;
      proven += row.proof == Proof::proven;
      for (size_t k = 0; k < covers.size(); ++k) {
        const auto& c = k < setup.periods.size() ? row.alone[k] : row.mixed[k - setup.periods.size()];
        covers[k].area += c.area;
        covers[k].delay = std::max(covers[k].delay, c.delay);
      }
    }
    std::print("{:8s} {:9d} {:8.4f} {:7d} {:8.2f} {:>10s}", setup.methods[m], size.ands,
               control ? static_cast<double>(size.ands) / static_cast<double>(control) : 1, size.levels, seconds, std::format("{}/{}", proven, regions.size()));
    for (const auto& c : covers) {
      std::print(" | {:12.3f} {:9.2f}", c.area, c.delay);
    }
    std::print("\n");
  }
}

void write_csv(const std::string& path, const Setup& setup, const std::vector<std::string>& files, const std::vector<Region>& regions) {
  std::ofstream out(path);
  if (!out) {
    throw std::runtime_error("cannot open " + path);
  }
  out << "region,method,ands,levels,seconds,proof";
  for (const std::string_view form : {"alone", "mixed"}) {
    for (const auto period : setup.periods) {
      out << std::format(",{0}_{1}_area,{0}_{1}_delay", form, period_name(period));
    }
  }
  out << '\n';
  for (size_t i = 0; i < files.size(); ++i) {
    const auto name = std::filesystem::path(files[i]).stem().string();
    for (size_t m = 0; m < setup.methods.size(); ++m) {
      const auto& row = regions[i].rows[m];
      out << std::quoted(name, '"', '"')
          << std::format(",{},{},{},{:.6f},{}", setup.methods[m], row.size.ands, row.size.levels, row.seconds,
                         row.proof == Proof::proven      ? "proven"
                         : row.proof == Proof::different ? "different"
                                                         : "undecided");
      for (const auto* covers : {&row.alone, &row.mixed}) {
        for (const auto& c : *covers) {
          out << std::format(",{:.6f},{:.4f}", c.area, c.delay);
        }
      }
      out << '\n';
    }
  }
  out.close();
  if (!out) {
    throw std::runtime_error("cannot write " + path);
  }
}

int run(std::span<char*> args) {
  Setup setup;
  std::string csv, liberty;
  std::vector<std::string> files;
  unsigned jobs = 1;
  const auto number = [](std::string_view text) {
    double value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value) || value < 0) {
      throw std::invalid_argument("not a number: " + std::string(text));
    }
    return value;
  };
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (!arg.starts_with("--")) {
      (liberty.empty() ? liberty : files.emplace_back()) = arg;
    } else if (i + 1 == args.size()) {
      throw std::invalid_argument("missing value of " + std::string(arg));
    } else if (arg == "--jobs") {
      const std::string_view count = args[++i];
      const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), jobs);
      if (error != std::errc{} || end != count.data() + count.size() || jobs == 0) {
        throw std::invalid_argument("--jobs requires a positive integer");
      }
      jobs = std::min(jobs, 256U);
    } else if (arg == "--period") {
      const std::string_view period = args[++i];
      setup.periods.push_back(period == "area" ? std::numeric_limits<double>::infinity() : number(period));
    } else if (arg == "--method") {
      setup.methods.emplace_back(args[++i]);
    } else if (arg == "--csv") {
      csv = args[++i];
    } else {
      throw std::invalid_argument("unknown option " + std::string(arg));
    }
  }
  if (files.empty()) {
    throw std::invalid_argument(
        "usage: rewrite_bench [--jobs N] [--period PS|0|area]... [--method none|sweep|own|shallow|dc2|dch]... [--csv FILE] LIBERTY REGION.blif...");
  }
  if (setup.periods.empty()) {
    setup.periods = {std::numeric_limits<double>::infinity(), 0};
  }
  if (setup.methods.empty()) {
    setup.methods = {"none", "sweep", "own", "shallow", "dc2", "dch"};
  }
  std::string why;
  setup.library = livehd::tmap::shared_match_library(liberty, why);
  if (!setup.library) {
    throw std::runtime_error(liberty + ": " + why);
  }
  std::vector<Region> regions(files.size());
  std::vector<std::string> errors(files.size());
  std::atomic<size_t> next = 0;
  {
    std::vector<std::jthread> lanes;
    for (unsigned lane = 0; lane < std::min<size_t>(jobs, files.size()); ++lane) {
      lanes.emplace_back([&] {
        const Session abc;
        for (size_t i = next++; i < files.size(); i = next++) {
          try {
            regions[i] = compare(abc, setup, files[i]);
          } catch (const std::exception& e) {
            errors[i] = e.what();
          }
        }
      });
    }
  }
  bool good = true;
  for (const auto& error : errors) {
    if (!error.empty()) {
      std::println(std::cerr, "{}", error);
      good = false;
    }
  }
  if (!good) {
    return 1;
  }
  print_table(setup, regions);
  if (!csv.empty()) {
    write_csv(csv, setup, files, regions);
  }
  for (size_t i = 0; i < files.size(); ++i) {
    for (size_t m = 0; m < setup.methods.size(); ++m) {
      if (regions[i].rows[m].proof != Proof::proven) {
        std::println(std::cerr, "{}: {} is {}", files[i], setup.methods[m], regions[i].rows[m].proof == Proof::different ? "WRONG" : "not proven");
        good = false;
      }
    }
  }
  return good ? 0 : 1;
}
}  // namespace

int main(int argc, char** argv) {
  try {
    return run({argv + 1, static_cast<size_t>(argc - 1)});
  } catch (const std::exception& e) {
    std::println(std::cerr, "{}", e.what());
    return 1;
  }
}
