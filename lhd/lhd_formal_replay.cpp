// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lhd_formal_replay.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <random>
#include <set>
#include <sstream>

#include "file_utils.hpp"
#include "lean_format.hpp"
#include "lhd_kernel_internal.hpp"
#include "node_util.hpp"
#include "rapidjson/document.h"

namespace lhd {

namespace {

namespace fs = std::filesystem;
namespace gu = livehd::graph_util;

std::string quote(const std::string& s) {
  std::string out = "'";
  for (const char ch : s) {
    out += ch == '\'' ? std::string{"'\\''"} : std::string(1, ch);
  }
  return out + "'";
}

std::string read_text(const std::string& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), {}};
}

std::string tail_of(const std::string& path) {
  const auto text = read_text(path);
  return text.size() > 400 ? text.substr(text.size() - 400) : text;
}

// A decimal value at `bits` bits, as Lean's `BitVec.ofNat` takes it.
std::string bv(int bits, const std::string& value) { return std::format("(BitVec.ofNat {} {})", std::max(1, bits), value.empty() ? "0" : value); }

// "0" for a value nobody gave; decimals compare as numbers (no leading zeros).
std::string norm(std::string v) {
  const auto nz = v.find_first_not_of('0');
  return nz == std::string::npos ? "0" : v.substr(nz);
}

std::string value_at(const std::map<std::string, std::string>& step, const std::string& name) {
  const auto it = step.find(name);
  return it == step.end() ? std::string{"?"} : norm(it->second);
}

// A random value of `bits` bits, in decimal (the upper bits are 0 past 64).
std::string random_value(std::mt19937_64& rng, int bits) {
  const uint64_t v = rng();
  return std::to_string(bits >= 64 ? v : (v & ((uint64_t{1} << bits) - 1)));
}

}  // namespace

Formal_replay::Formal_replay(Options& opts, Result& res, Lean_goals goals, std::string unit, std::string dir, std::vector<std::string> routes,
                             std::string broken)
    : opts_(opts)
    , res_(res)
    , goals_(std::move(goals))
    , unit_(std::move(unit))
    , base_(lean_export::sanitize_lean(unit_))
    , dir_(std::move(dir))
    , routes_(std::move(routes))
    , broken_(std::move(broken)) {
  dir_ = fs::absolute(dir_).lexically_normal().string();  // the Lean routes run from another folder
  fs::remove_all(dir_);
  fs::create_directories(dir_);
  auto* g = goals_.graph.get();
  graph_name_ = std::string{g->get_name()};

  // The ports, and which inputs are clocks (an edge, not a value).
  std::set<std::string> clocks;
  for (const auto node : g->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Memory) {
      free_start_.emplace_back(gu::node_name_of(node));
      continue;
    }
    if (!gu::is_type_flop(node)) {
      continue;
    }
    if (const auto clk = gu::get_driver_of_sink_name(node, "clock_pin"); !clk.is_invalid() && gu::is_graph_input_pin(clk)) {
      clocks.insert(std::string{clk.get_pin_name()});
    }
    const auto rst = gu::get_driver_of_sink_name(node, "reset_pin");
    if (rst.is_invalid() || (rst.is_const() && gu::const_of(rst).is_known_false())) {
      const auto q = node.get_driver_pin(0);
      std::string name{q.is_invalid() ? std::string_view{} : q.get_pin_name()};
      free_start_.push_back(name.empty() ? std::string{gu::node_name_of(node)} : name);
    }
  }
  const auto io = g->get_io();
  for (const auto& d : io->get_input_pin_decls()) {
    if (clocks.contains(d.name)) {
      continue;
    }
    const int bits = d.bits > 0 ? static_cast<int>(d.bits) : std::max(1, gu::bits_of(g->get_input_pin(d.name)));
    inputs_.emplace_back(d.name, bits);
  }
  for (const auto& d : io->get_output_pin_decls()) {
    outputs_.push_back(d.name);
  }

  // The tools: LEAN_PATH names the build of formal/lean, as for formal.proofs.
  if (const char* lp = std::getenv("LEAN_PATH"); lp != nullptr) {
    lean_path_ = lp;
  }
  for (size_t from = 0; from <= lean_path_.size() && toolchain_dir_.empty();) {
    const auto to = std::min(lean_path_.find(':', from), lean_path_.size());
    const fs::path e = lean_path_.substr(from, to - from);
    if (!e.empty() && fs::exists(e.parent_path() / "lean-toolchain")) {
      toolchain_dir_ = fs::absolute(e.parent_path()).lexically_normal().string();
    }
    from = to + 1;
  }
  Eprp_var::Eprp_dict labels;
  merge_sets(opts_, "formal", labels);
  if (const auto it = labels.find("replay_cert_run"); it != labels.end() && !it->second.empty()) {
    cert_run_ = it->second;
  } else if (!toolchain_dir_.empty()) {
    cert_run_ = (fs::path(toolchain_dir_) / "../../pass/lean/tools/sim/cert_run.lean").lexically_normal().string();
  }
  const std::string no_lean = lean_path_.empty() ? "LEAN_PATH does not name the build of formal/lean (LeanSemanticPrimitives)" : std::string{};
  for (const auto& r : routes_) {
    if (r == "model" && !no_lean.empty()) {
      unavailable_[r] = no_lean;
    } else if (r == "ir" || r == "vc" || r == "fp") {
      if (!no_lean.empty()) {
        unavailable_[r] = no_lean;
      } else if (cert_run_.empty() || !fs::exists(cert_run_)) {
        unavailable_[r] = std::format("no cert_run{}; set formal.replay_cert_run", cert_run_.empty() ? "" : " at " + cert_run_);
      }
    }
  }
  const auto wanted = [&](std::string_view r) { return std::ranges::find(routes_, r) != routes_.end() && !unavailable_.contains(std::string{r}); };
  const bool cert_wanted = wanted("ir") || wanted("vc") || wanted("fp");

  // Each route's copy of the unit. A broken one is written last, after every
  // goal output of the graph is inverted.
  const auto short_name = graph_name_.substr(graph_name_.rfind('.') + 1);
  const auto emit_lean = [&](const std::string& out, bool cert) {
    Options o = opts_;
    o.emit_dirs = {
        {"lean", out}
    };
    o.top = short_name;
    std::erase_if(o.sets, [](const auto& s) { return s.first == "formal.lean.mode" || s.first == "formal.lean.emit_cert"; });
    if (cert) {
      o.sets.emplace_back("formal.lean.mode", "verified_compiler");
    } else {
      o.sets.emplace_back("formal.lean.mode", "legacy");      // named: an earlier pass.lean run must not choose it
      o.sets.emplace_back("formal.lean.emit_cert", "false");  // the goals read `_comb` and `_next` only
    }
    Eprp_var unit_var;  // a pass keeps its labels in the var: one var per run
    unit_var.graphs.push_back(goals_.graph);
    emit_lean_outputs(o, res_, unit_var);
  };
  const auto export_route = [&](const std::string& which) {
    try {
      if (which == "model" && wanted("model")) {
        emit_lean(dir_ + "/model", false);
      } else if (which == "sim" && wanted("sim")) {
        goals_.library->save(dir_ + "/lg");
      } else if (which == "cert" && cert_wanted) {
        emit_lean(dir_ + "/cert", true);
      }
    } catch (const Lhd_error& e) {
      for (const auto& r : which == "cert" ? std::vector<std::string>{"ir", "vc", "fp"} : std::vector<std::string>{which}) {
        unavailable_.emplace(r, std::format("the unit could not be exported: {}", e.msg));
      }
    }
  };
  for (const auto* which : {"model", "sim", "cert"}) {
    if (broken_ != which) {
      export_route(which);
    }
  }
  if (!broken_.empty()) {
    for (const auto& item : goals_.items) {
      if (item.assume) {
        continue;
      }
      auto out = g->get_output_pin(item.port);
      const auto cond = out.get_driver_pin();
      out.del_sink();
      const auto inv = gu::create_typed_node(*g, Ntype_op::Not, 1);
      cond.connect_sink(inv.create_sink_pin(0));
      inv.create_driver_pin(0).connect_sink(out);
    }
    export_route(broken_);
  }

  // The model's fields, from its field mapping (`-- in_x -> x`).
  if (wanted("model")) {
    const auto lgraph = std::format("{}/model/{}_Lgraph.lean", dir_, base_);
    // The root module of formal/lean is not part of the plain-lean build
    // (.olean-dev); the model reads only its Mathlib-free modules, which are.
    bool root = false;
    for (size_t from = 0; from <= lean_path_.size() && !root;) {
      const auto to = std::min(lean_path_.find(':', from), lean_path_.size());
      root = to > from && fs::exists(fs::path(lean_path_.substr(from, to - from)) / "LeanSemanticPrimitives.olean");
      from = to + 1;
    }
    if (auto model = read_text(lgraph); !root && model.contains("\nimport LeanSemanticPrimitives\n")) {
      std::string imports;
      for (const auto* m : {"SemanticPrimitives", "Translation.LGraphModel", "Translation.FastBV", "Translation.GraphRefine", "Translation.LegacyFast",
                            "Translation.WholeArray", "Translation.LegacyMem"}) {
        imports += std::format("import LeanSemanticPrimitives.{}\n", m);
      }
      model.replace(model.find("\nimport LeanSemanticPrimitives\n") + 1, std::string_view{"import LeanSemanticPrimitives\n"}.size(), imports);
      std::ofstream(lgraph) << model;
    }
    std::istringstream text(read_text(lgraph));
    for (std::string line; std::getline(text, line);) {
      if (line.starts_with(std::format("structure {}_state", base_))) {
        model_state_ = true;
      }
      if (line.starts_with(std::format("structure {}_edges", base_))) {
        unavailable_["model"] = "the model has several clock domains";
      }
      if (!line.starts_with("-- in_") && !line.starts_with("-- out_")) {
        continue;
      }
      const auto arrow = line.find(" -> ");
      if (arrow == std::string::npos) {
        continue;
      }
      const auto field = line.substr(3, arrow - 3);
      const auto port = line.substr(arrow + 4);
      (field.starts_with("in_") ? model_inputs_ : model_outputs_).emplace(port, field);
    }
    if (!unavailable_.contains("model")
        && lean(std::format("-R {} -o {} {}", quote(dir_ + "/model"), quote(std::format("{}/model/{}_Lgraph.olean", dir_, base_)), quote(lgraph)),
                dir_ + "/model/build.log")
               != 0) {
      unavailable_["model"] = std::format("lean does not accept the exported model: {}", tail_of(dir_ + "/model/build.log"));
    }
  }
}

// `lean` from the folder of formal/lean, so its toolchain is the one that built LEAN_PATH.
int Formal_replay::lean(const std::string& args, const std::string& log) const {
  const auto lp = std::format("{}/model:{}", dir_, lean_path_);
  const auto cmd = std::format("cd {} && LEAN_PATH={} lean {} > {} 2>&1", quote(toolchain_dir_.empty() ? dir_ : toolchain_dir_), quote(lp), args, quote(log));
  return std::system(cmd.c_str());
}

std::vector<Replay_run> Formal_replay::run(const Replay_stim& stim, const std::string& tag) {
  std::vector<Replay_run> out;
  for (const auto& r : routes_) {
    if (const auto it = unavailable_.find(r); it != unavailable_.end()) {
      out.push_back({.route = r, .error = it->second, .steps = {}});
    } else if (r == "model") {
      out.push_back(run_model(stim, tag));
    } else if (r == "sim") {
      out.push_back(run_sim(stim, tag));
    } else {
      out.push_back(run_cert(r, stim, tag));
    }
  }
  return out;
}

// The model the goals are stated over, stepped from the zero state: `<Unit>_comb`
// before the edge, `<Unit>_next` for the edge, the cycles of `after` and `out`.
Replay_run Formal_replay::run_model(const Replay_stim& stim, const std::string& tag) {
  Replay_run run{.route = "model", .error = {}, .steps = {}};
  const auto file = std::format("{}/model/Replay_{}.lean", dir_, tag);
  std::string rows;
  for (const auto& cycle : stim.cycles) {
    std::string fields;
    for (const auto& [port, bits] : inputs_) {
      const auto f = model_inputs_.find(port);
      const auto v = cycle.find(port);
      if (f == model_inputs_.end() || v == cycle.end()) {
        continue;
      }
      fields += std::format("{}{} := {}", fields.empty() ? "" : ", ", f->second, bv(bits, v->second));
    }
    rows += std::format("{}  {{ (default : {}_in){} }}", rows.empty() ? "" : ",\n", base_, fields.empty() ? "" : " with " + fields);
  }
  std::string print;
  for (const auto& port : outputs_) {
    if (const auto f = model_outputs_.find(port); f != model_outputs_.end()) {
      print += std::format(" {}={{o.{}.toNat}}", port, f->second);
    }
  }
  std::ofstream(file) << std::format(
      "import {0}_Lgraph\nopen {0}_Lgraph\n\ndef replayInputs : Array {0}_in := #[\n{1}]\n\n"
      "def main : IO Unit := do\n{2}  for k in [0:{3}] do\n    let i := replayInputs[k]!\n    let o := {0}_comb i{4}\n"
      "    IO.println s!\"STEP {{k}}{5}\"\n{6}",
      base_, rows, model_state_ ? std::format("  let mut s : {}_state := default\n", base_) : std::string{}, stim.cycles.size(), model_state_ ? " s" : "",
      print, model_state_ ? std::format("    s := {}_next i s\n", base_) : std::string{});
  const auto log = std::format("{}/model/Replay_{}.log", dir_, tag);
  if (lean(std::format("--run {}", quote(file)), log) != 0) {
    run.error = std::format("lean --run failed: {}", tail_of(log));
    return run;
  }
  std::istringstream text(read_text(log));
  for (std::string line; std::getline(text, line);) {
    if (!line.starts_with("STEP ")) {
      continue;
    }
    std::istringstream words(line.substr(5));
    std::string k;
    words >> k;
    std::map<std::string, std::string> step;
    for (std::string kv; words >> kv;) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        step.emplace(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }
    run.steps.push_back(std::move(step));
  }
  return run;
}

// A route of cert_run on the certificate: stim v1 in, `STEP k <outputs>` out.
Replay_run Formal_replay::run_cert(const std::string& route, const Replay_stim& stim, const std::string& tag) {
  Replay_run run{.route = route, .error = {}, .steps = {}};
  const auto io_text = read_text(std::format("{}/cert/{}_io.json", dir_, base_));
  rapidjson::Document io;
  io.Parse(io_text.c_str());
  if (io.HasParseError() || !io.IsObject() || !io.HasMember("inputs") || !io.HasMember("outputs")) {
    run.error = "the certificate's _io.json cannot be read";
    return run;
  }
  std::map<std::string, std::pair<int, int>> in;  // name -> ordinal, width
  for (const auto& e : io["inputs"].GetArray()) {
    if (e.HasMember("free_value")) {
      continue;
    }
    in.emplace(e["name"].GetString(), std::make_pair(e["ordinal"].GetInt(), e["width"].GetInt()));
  }
  std::vector<std::string> outs(io["outputs"].GetArray().Size());
  for (const auto& e : io["outputs"].GetArray()) {
    const auto k = static_cast<size_t>(e["ordinal"].GetInt());
    if (k < outs.size()) {
      outs[k] = e["name"].GetString();
    }
  }
  const auto stim_file = std::format("{}/cert/{}_{}.stim", dir_, tag, route);
  {
    std::ofstream f(stim_file);
    f << "stim v1\n# the inputs of a replay (lhd formal verify)\n";
    for (size_t k = 0; k < stim.cycles.size(); ++k) {
      for (const auto& [name, value] : stim.cycles[k]) {
        const auto it = in.find(name);
        if (it != in.end() && norm(value) != "0") {
          f << std::format("at {} in {} {} {}\n", k, it->second.first, it->second.second, norm(value));
        }
      }
    }
  }
  const auto trace = std::format("{}/cert/{}_{}", dir_, tag, route);
  fs::remove_all(trace);
  const auto args = std::format("{} stim:{} max:{} route:{} init:zero trace:{}", quote(std::format("{}/cert/{}.dcert", dir_, base_)), quote(stim_file),
                                stim.cycles.size(), route, quote(trace));
  const auto log = trace + ".log";
  int st = 0;
  if (cert_run_.ends_with(".lean")) {
    st = lean(std::format("--run {} {}", quote(cert_run_), args), log);
  } else {
    st = std::system(std::format("{} {} > {} 2>&1", quote(cert_run_), args, quote(log)).c_str());
  }
  if (st != 0) {
    run.error = std::format("cert_run route:{} failed: {}", route, tail_of(log));
    return run;
  }
  std::istringstream text(read_text(trace + "/steps.trace"));
  for (std::string line; std::getline(text, line);) {
    if (!line.starts_with("STEP ")) {
      continue;
    }
    std::istringstream words(line.substr(5));
    std::string k;
    words >> k;
    std::map<std::string, std::string> step;
    for (size_t o = 0; o < outs.size(); ++o) {
      std::string v;
      if (!(words >> v)) {
        break;
      }
      step.emplace(outs[o], v);
    }
    run.steps.push_back(std::move(step));
  }
  return run;
}

// `lhd sim` on the same graph: a test drives the inputs of each cycle, and
// `--probe` reads the outputs during the cycle, which is before the edge
// (sim/formats/trace.md; a `puts` before `step` would still see the inputs of
// the cycle before).
Replay_run Formal_replay::run_sim(const Replay_stim& stim, const std::string& tag) {
  Replay_run run{.route = "sim", .error = {}, .steps = {}};
  const auto test = std::format("replay_{}", tag);
  std::string text = std::format("const dut = import(\"lg:{}\")\n\ntest {} {{\n  mut d = dut\n", graph_name_, test);
  for (const auto& [port, bits] : inputs_) {
    std::string arr;
    for (const auto& cycle : stim.cycles) {
      const auto v = cycle.find(port);
      arr += (arr.empty() ? "" : ", ") + (v == cycle.end() ? std::string{"0"} : norm(v->second));
    }
    text += std::format("  const drv_{} = [{}]\n", lean_export::sanitize_lean(port), arr);
  }
  text += std::format("  tick {} {{\n", stim.cycles.size());
  for (const auto& [port, bits] : inputs_) {
    text += std::format("    d.{} = drv_{}[clock]\n", port, lean_export::sanitize_lean(port));
  }
  text += "    step\n  }\n}\n";
  const auto tb = std::format("{}/sim/{}.prp", dir_, test);
  fs::create_directories(dir_ + "/sim");
  std::ofstream(tb) << text;
  std::string probe;
  for (const auto& port : outputs_) {
    probe += (probe.empty() ? "d." : ",d.") + port;
  }
  const auto log = std::format("{}/sim/{}.log", dir_, test);
  const auto lhd_bin = livehd::file_utils::get_exe_path() + "/lhd";
  const auto cmd = std::format("{} sim lg:{} {} --workdir {} --probe {} --set sim.init_zero=true --set sim.tune.profile=off --diag-fmt pretty > {} 2>&1",
                               quote(lhd_bin), quote(dir_ + "/lg"), quote(tb), quote(std::format("{}/sim/w_{}", dir_, tag)), quote(probe), quote(log));
  if (std::system(cmd.c_str()) != 0) {
    run.error = std::format("lhd sim failed: {}", tail_of(log));
    return run;
  }
  std::istringstream lines(read_text(log));
  for (std::string line; std::getline(lines, line);) {
    const auto at = line.find("{\"probe\":");
    if (at == std::string::npos) {
      continue;
    }
    rapidjson::Document doc;
    doc.Parse(line.c_str() + at);
    if (doc.HasParseError() || !doc["probe"].IsObject() || !doc["probe"].HasMember("rows") || !doc["probe"]["rows"].IsArray()) {
      run.error = "lhd sim --probe printed no rows";
      return run;
    }
    for (const auto& row : doc["probe"]["rows"].GetArray()) {
      std::map<std::string, std::string> step;
      for (const auto& port : outputs_) {
        const auto key = "d." + port;
        if (row.HasMember(key.c_str())) {
          const auto& v = row[key.c_str()];
          step.emplace(port, v.IsUint64() ? std::to_string(v.GetUint64()) : v.IsString() ? std::string{v.GetString()} : std::string{"?"});
        }
      }
      run.steps.push_back(std::move(step));
    }
  }
  if (run.steps.empty()) {
    run.error = std::format("lhd sim --probe printed no rows: {}", tail_of(log));
  }
  return run;
}

namespace {

// The first output that differs between two runs at cycles `from`..`to`.
std::string first_difference(const Replay_run& a, const Replay_run& b, const std::vector<std::string>& outputs, size_t from, size_t to) {
  for (size_t k = from; k <= to; ++k) {
    if (k >= a.steps.size() || k >= b.steps.size()) {
      return std::format("cycle {}: {} gave {} cycles, {} gave {}", k, a.route, a.steps.size(), b.route, b.steps.size());
    }
    for (const auto& o : outputs) {
      const auto va = value_at(a.steps[k], o);
      const auto vb = value_at(b.steps[k], o);
      if (va != vb) {
        return std::format("cycle {} output {}: {} {}, {} {}", k, o, a.route, va, b.route, vb);
      }
    }
  }
  return {};
}

}  // namespace

std::vector<Goal_replay> replay_refuted(Formal_replay& replay, const livehd::lec::Verify_result& r) {
  std::vector<Goal_replay> out;
  const auto ports = lean_goal_ports(replay.goals(), r);
  std::vector<std::string> givens;
  for (const auto& item : replay.goals().items) {
    if (item.assume) {
      givens.push_back(item.port);
    }
  }
  std::set<std::string> known;
  for (const auto& [name, bits] : replay.inputs()) {
    known.insert(name);
  }
  int n = 0;
  for (const auto& p : r.props) {
    if (p.verdict != livehd::lec::Verdict::Refuted || p.kind == "assume" || p.trace.empty() || p.refuted_at < 0) {
      continue;
    }
    Goal_replay g;
    g.prop = &p;
    const auto port = ports.find(&p);
    if (port == ports.end()) {
      g.verdict = "skipped";
      g.detail = "the goal has no output in the exported unit";
      out.push_back(std::move(g));
      continue;
    }
    g.goal = port->second;
    const auto& tr = p.trace;
    const size_t at = static_cast<size_t>(p.refuted_at);
    const size_t from = static_cast<size_t>(std::max(0, tr.reset_cycles));
    Replay_stim stim;
    std::set<std::string> given_inputs;
    for (const auto& cycle : tr.cycles) {
      std::map<std::string, std::string> c;
      for (const auto& in : cycle.inputs) {
        if (known.contains(in.name)) {
          c.emplace(in.name, in.value);
          given_inputs.insert(in.name);
        }
      }
      stim.cycles.push_back(std::move(c));
    }
    // What the trace leaves to the replay: inputs it does not give (a closed
    // child's outputs, an unknown constant) and the start of state no reset sets.
    std::vector<std::string> open;
    for (const auto& [name, bits] : replay.inputs()) {
      if (!given_inputs.contains(name)) {
        open.push_back("input " + name);
      }
    }
    for (const auto& s : replay.free_start()) {
      open.push_back("the start of " + s);
    }
    const auto runs = replay.run(stim, std::format("g{}", n++));
    std::vector<std::string> problems;
    const Replay_run* first = nullptr;
    int ran = 0;
    for (const auto& run : runs) {
      if (!run.error.empty()) {
        g.routes[run.route] = "not run: " + run.error;
        continue;
      }
      ++ran;
      std::string saw;
      if (run.steps.size() <= at) {
        saw = std::format("{} cycle(s), the trace has {}", run.steps.size(), at + 1);
      } else if (value_at(run.steps[at], g.goal) != "0") {
        saw = std::format("the goal holds at cycle {}", at);
      } else {
        for (size_t k = from; k < at && saw.empty(); ++k) {
          if (value_at(run.steps[k], g.goal) != "1") {
            saw = std::format("the goal fails already at cycle {}", k);
          }
        }
        for (size_t k = from; k <= at && saw.empty(); ++k) {
          for (const auto& gv : givens) {
            if (value_at(run.steps[k], gv) != "1") {
              saw = std::format("{} does not hold at cycle {}", gv, k);
              break;
            }
          }
        }
      }
      if (saw.empty() && first != nullptr) {
        saw = first_difference(*first, run, replay.outputs(), from, at);
      }
      if (first == nullptr) {
        first = &run;
      }
      g.routes[run.route] = saw.empty() ? std::format("the goal fails at cycle {}", at) : saw;
      if (!saw.empty()) {
        problems.push_back(std::format("{}: {}", run.route, saw));
      }
    }
    std::string routes;
    std::string not_run;
    for (const auto& run : runs) {
      auto& list = run.error.empty() ? routes : not_run;
      list += (list.empty() ? "" : ", ") + run.route;
    }
    if (ran == 0) {
      g.verdict = "skipped";
      g.detail = "no route ran";
      for (const auto& [route, why] : g.routes) {
        g.detail += std::format("; {} {}", route, why);
      }
    } else if (problems.empty()) {
      g.verdict = "agree";
      g.detail = std::format("{} reproduce the failure at cycle {}", routes, at);
    } else if (!open.empty()) {
      g.verdict = "inconclusive";
      g.detail = std::format("{}; the trace does not give {}", problems.front(), open.front());
    } else {
      g.verdict = "disagree";
      g.detail = std::format("the encodings differ: {}", problems.front());
    }
    if (!not_run.empty() && ran > 0) {
      g.detail += std::format("; not run: {}", not_run);
    }
    std::print("    replay: {} ({})\n", g.verdict == "disagree" ? "DISAGREE" : g.verdict, g.detail);
    out.push_back(std::move(g));
  }
  return out;
}

std::vector<std::string> replay_consistency(Formal_replay& replay, int traces, int cycles, int reset, uint64_t seed, std::string& summary) {
  std::vector<std::string> diffs;
  std::mt19937_64 rng(seed);
  const auto& goals = replay.goals();
  int ran_routes = 0;
  std::set<std::string> ran;
  for (int t = 0; t < traces; ++t) {
    Replay_stim stim;
    for (int k = 0; k < reset + cycles; ++k) {
      std::map<std::string, std::string> c;
      for (const auto& [name, bits] : replay.inputs()) {
        if (name == goals.reset) {
          c.emplace(name, (k < reset) != goals.reset_low ? "1" : "0");
        } else {
          c.emplace(name, random_value(rng, bits));
        }
      }
      stim.cycles.push_back(std::move(c));
    }
    const auto runs = replay.run(stim, std::format("t{}", t));
    const Replay_run* first = nullptr;
    for (const auto& run : runs) {
      if (!run.error.empty()) {
        if (t == 0) {
          diffs.push_back(std::format("{} did not run: {}", run.route, run.error));
        }
        continue;
      }
      ran.insert(run.route);
      if (first == nullptr) {
        first = &run;
        continue;
      }
      if (const auto d = first_difference(*first, run, replay.outputs(), static_cast<size_t>(reset), static_cast<size_t>(reset + cycles - 1)); !d.empty()) {
        diffs.push_back(std::format("trace {}: {}", t, d));
      }
    }
  }
  ran_routes = static_cast<int>(ran.size());
  std::string names;
  for (const auto& r : ran) {
    names += (names.empty() ? "" : ", ") + r;
  }
  summary = std::format("{} random trace(s) of {} cycle(s) after {} of reset (seed {}) on {} route(s): {}", traces, cycles, reset, seed, ran_routes,
                        names.empty() ? "none" : names);
  if (ran_routes < 2) {
    diffs.push_back("fewer than two routes ran, so nothing was compared");
  }
  return diffs;
}

std::string goal_replay_json(const Goal_replay& g) {
  const auto esc = [](std::string_view s) {
    std::string o;
    for (const char c : s) {
      if (c == '"' || c == '\\') {
        o += '\\';
        o += c;
      } else if (static_cast<unsigned char>(c) < 0x20) {
        o += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
      } else {
        o += c;
      }
    }
    return o;
  };
  std::string routes;
  for (const auto& [route, saw] : g.routes) {
    routes += std::format("{}\"{}\": \"{}\"", routes.empty() ? "" : ", ", esc(route), esc(saw));
  }
  return std::format("{{\"verdict\": \"{}\", \"goal\": \"{}\", \"detail\": \"{}\", \"routes\": {{{}}}}}", esc(g.verdict), esc(g.goal), esc(g.detail), routes);
}

}  // namespace lhd
