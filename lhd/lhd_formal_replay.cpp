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
#include "encode.hpp"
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

std::vector<std::string> str_split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t from = 0;
  for (size_t at = s.find(sep); at != std::string::npos; at = s.find(sep, from)) {
    out.push_back(s.substr(from, at - from));
    from = at + 1;
  }
  out.push_back(s.substr(from));
  return out;
}

std::string read_text(const std::string& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), {}};
}

std::string tail_of(const std::string& path) {
  const auto text = read_text(path);
  return text.size() > 400 ? text.substr(text.size() - 400) : text;
}

// "0" for a value nobody gave; decimals compare as numbers (no leading zeros).
std::string norm(std::string v) {
  const auto nz = v.find_first_not_of('0');
  return nz == std::string::npos ? "0" : v.substr(nz);
}

std::string value_at(const std::map<std::string, std::string>& step, const std::string& name) {
  const auto it = step.find(name);
  return it == step.end() ? std::string{"?"} : norm(it->second);
}

// A decimal value in hex (any width).
std::string dec_to_hex(const std::string& dec) {
  std::string d = dec.empty() ? std::string{"0"} : dec;
  std::string hex;
  while (!(d.size() == 1 && d[0] == '0')) {
    std::string q;
    int rem = 0;
    for (const char ch : d) {
      const int cur = rem * 10 + (ch - '0');
      if (!q.empty() || cur / 16 != 0) {
        q += static_cast<char>('0' + cur / 16);
      }
      rem = cur % 16;
    }
    hex.insert(hex.begin(), "0123456789abcdef"[rem]);
    d = q.empty() ? std::string{"0"} : q;
  }
  return hex.empty() ? std::string{"0"} : hex;
}

// A `$readmemh` image: each entry at its address; an entry left out is 0.
void write_image(const std::string& path, const std::map<uint64_t, std::string>& entries) {
  std::ofstream f(path);
  for (const auto& [at, v] : entries) {
    f << std::format("@{:x}\n{}\n", at, dec_to_hex(v));
  }
}

// The memories an export's `<Unit>_io.json` lists.
struct Io_memory {
  std::string name;  // the Lean selector's RTL name
  std::string inst;  // the graph's memory
  std::string sim;   // lhd sim's name
  int ordinal = -1;
  int aw = 1;
  int dw = 1;
};
std::vector<Io_memory> read_io_memories(const std::string& path) {
  std::vector<Io_memory> out;
  const auto text = read_text(path);
  rapidjson::Document io;
  io.Parse(text.c_str());
  if (io.HasParseError() || !io.IsObject() || !io.HasMember("memories") || !io["memories"].IsArray()) {
    return out;
  }
  for (const auto& m : io["memories"].GetArray()) {
    Io_memory r;
    const auto str = [&](const char* k) { return m.HasMember(k) && m[k].IsString() ? std::string{m[k].GetString()} : std::string{}; };
    const auto num = [&](const char* k, int dflt) { return m.HasMember(k) && m[k].IsInt() ? m[k].GetInt() : dflt; };
    r.name = str("name");
    r.inst = str("inst");
    r.sim = str("sim");
    r.ordinal = num("ordinal", -1);
    r.aw = num("aw", 1);
    r.dw = num("dw", 1);
    out.push_back(std::move(r));
  }
  return out;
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
  std::vector<hhds::Node_class> flops;
  for (const auto node : g->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Memory) {
      for (const auto& clk : gu::inp_drivers_of(node, "clock_pin")) {  // a clock, not a value to drive
        if (!clk.is_invalid() && gu::is_graph_input_pin(clk)) {
          clocks.insert(std::string{clk.get_pin_name()});
        }
      }
      const auto type = gu::get_driver_of_sink_name(node, "type");
      if (type.is_const() && gu::const_of(type).is_just_i64() && gu::const_of(type).to_just_i64() == 2) {
        continue;  // a clockless array holds no state
      }
      const auto sig = livehd::lec::read_mem_sig(node);
      Start_mem m;
      m.name = std::string{gu::node_name_of(node)};
      m.size = sig.size;
      m.bits = sig.bits;
      const auto rst = gu::get_driver_of_sink_name(node, "reset");
      m.reset = !rst.is_invalid() && !(rst.is_const() && gu::const_of(rst).is_known_false());
      if (m.reset) {
      } else if (!gu::get_driver_of_sink_name(node, "initial").is_invalid()) {
        m.why = "its contents come from its initializer, and the solver may start it elsewhere";
      } else if (sig.size <= 0 || sig.bits <= 0) {
        m.why = "its shape is unknown";
      } else {
        // Its power-on contents come from a file each run reads.
        m.loaded = true;
        m.image = std::format("{}/img/m{}.hex", dir_, start_mems_.size());
        fs::create_directories(dir_ + "/img");
        std::ofstream(m.image).flush();
        gu::create_const(*g, *Dlop::create_string(hlop::memory_image_command(16, m.image))).connect_sink(gu::find_sink_pin(node, "initial").is_invalid()
                                                                                                        ? node.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "initial"))
                                                                                                        : gu::find_sink_pin(node, "initial"));
      }
      start_mems_.push_back(std::move(m));
      continue;
    }
    if (!gu::is_type_flop(node) || node.get_driver_pin(0).is_invalid()) {
      continue;
    }
    if (const auto clk = gu::get_driver_of_sink_name(node, "clock_pin"); !clk.is_invalid() && gu::is_graph_input_pin(clk)) {
      clocks.insert(std::string{clk.get_pin_name()});
    }
    // A fluid flop (two entries) and a register of several stages hold more
    // state than their output: they start at reset (open when none sets them).
    if (gu::type_op_of(node) != Ntype_op::Flop || !gu::get_driver_of_sink_name(node, "pipe_min").is_invalid()
        || !gu::get_driver_of_sink_name(node, "pipe_max").is_invalid()) {
      const auto rst = gu::get_driver_of_sink_name(node, "reset_pin");
      if (rst.is_invalid() || (rst.is_const() && gu::const_of(rst).is_known_false())) {
        unstarted_.emplace_back(gu::node_name_of(node));
      }
      continue;
    }
    flops.push_back(node);
  }
  // Every register reads, in cycle 0, the value a run starts it at: while the
  // input `lhd_replay_start` is high (cycle 0 of a replay) the readers of a
  // register see the input `lhd_replay_s<k>` instead. So every route starts
  // from the counterexample's state with no state format of its own, and with
  // the input low the unit is unchanged.
  {
    const auto io = g->get_io();
    hhds::Port_id next = 1;
    for (const auto& d : io->decls_in_port_order()) {
      next = std::max<hhds::Port_id>(next, d.decl->port_id + 1);
    }
    const auto add_input = [&](const std::string& name, int32_t bits, bool is_unsigned) {
      io->add_input(name, next++);
      io->set_bits(name, bits);
      io->set_unsign(name, is_unsigned);
      auto in = g->get_input_pin(name);
      if (is_unsigned) {
        gu::set_ubits(in, bits);
      } else {
        gu::set_sbits(in, bits);
      }
      return in;
    };
    if (!flops.empty()) {
      const auto start = add_input(std::string{k_start}, 1, true);
      int k = 0;
      for (const auto& node : flops) {
        const auto q = node.get_driver_pin(0);
        const int32_t bits = std::max<int32_t>(1, gu::bits_of(q));
        const bool is_unsigned = gu::is_unsign(q);
        Start_reg r;
        r.port = std::format("lhd_replay_s{}", k++);
        r.bits = bits;
        r.keys.push_back(livehd::lec::canon_flop_name(gu::node_name_of(node)));
        if (const auto pn = q.get_pin_name(); !pn.empty()) {
          r.keys.push_back(livehd::lec::canon_flop_name(pn));
        }
        const auto rst = gu::get_driver_of_sink_name(node, "reset_pin");
        r.no_reset = rst.is_invalid() || (rst.is_const() && gu::const_of(rst).is_known_false());
        r.name = std::string{gu::node_name_of(node)};
        std::vector<hhds::Edge_class> uses;
        for (const auto& e : node.out_edges()) {
          if (e.driver.get_port_id() == q.get_port_id()) {
            uses.push_back(e);
          }
        }
        const auto in = add_input(r.port, bits, is_unsigned);
        const auto mux = gu::create_typed_node(*g, Ntype_op::Mux);
        start.connect_sink(mux.create_sink_pin(0));
        q.connect_sink(mux.create_sink_pin(1));
        in.connect_sink(mux.create_sink_pin(2));
        const auto out = mux.create_driver_pin(0);
        if (is_unsigned) {
          gu::set_ubits(out, bits);
        } else {
          gu::set_sbits(out, bits);
        }
        for (const auto& e : uses) {
          const auto sink = e.sink;
          e.del_edge();
          out.connect_sink(sink);
        }
        // A register that holds while its enable is low holds what its
        // readers see, the start value in cycle 0: the enable becomes a mux
        // in front of din (`en ? din : held`), and the register has none.
        if (const auto en = gu::get_driver_of_sink_name(node, "enable"); !en.is_invalid() && !(en.is_const() && gu::const_of(en).is_known_true())) {
          const auto din = gu::get_driver_of_sink_name(node, "din");
          const auto hold = gu::create_typed_node(*g, Ntype_op::Mux);
          en.connect_sink(hold.create_sink_pin(0));
          out.connect_sink(hold.create_sink_pin(1));
          din.connect_sink(hold.create_sink_pin(2));
          const auto hold_out = hold.create_driver_pin(0);
          if (is_unsigned) {
            gu::set_ubits(hold_out, bits);
          } else {
            gu::set_sbits(hold_out, bits);
          }
          const auto din_sink = gu::find_sink_pin(node, "din");
          gu::drop_drivers(gu::find_sink_pin(node, "enable"));
          gu::drop_drivers(din_sink);
          hold_out.connect_sink(din_sink);
        }
        start_regs_.push_back(std::move(r));
      }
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
  if (const auto it = labels.find("replay_lean"); it != labels.end() && !it->second.empty()) {
    lean_ = it->second;
  }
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
    const auto built = [&](std::string_view olean) {
      for (size_t from = 0; from <= lean_path_.size();) {
        const auto to = std::min(lean_path_.find(':', from), lean_path_.size());
        if (to > from && fs::exists(fs::path(lean_path_.substr(from, to - from)) / olean)) {
          return true;
        }
        from = to + 1;
      }
      return false;
    };
    auto model = read_text(lgraph);
    bool rewrote = false;
    if (!built("LeanSemanticPrimitives.olean") && model.contains("\nimport LeanSemanticPrimitives\n")) {
      std::string imports;
      for (const auto* m : {"SemanticPrimitives", "Translation.LGraphModel", "Translation.FastBV", "Translation.GraphRefine", "Translation.LegacyFast",
                            "Translation.WholeArray", "Translation.LegacyMem"}) {
        imports += std::format("import LeanSemanticPrimitives.{}\n", m);
      }
      model.replace(model.find("\nimport LeanSemanticPrimitives\n") + 1, std::string_view{"import LeanSemanticPrimitives\n"}.size(), imports);
      rewrote = true;
    }
    // A model with memories imports OpBridge, which needs Mathlib and is not
    // part of that build either; only the certificate's proofs use it, and the
    // model route's export emits none.
    if (constexpr std::string_view op = "\nimport LeanSemanticPrimitives.Translation.OpBridge\n";
        !built("LeanSemanticPrimitives/Translation/OpBridge.olean") && model.contains(op) && model.contains("emission disabled by lean.emit_cert=false")) {
      model.erase(model.find(op) + 1, op.size() - 1);
      if (const auto at = model.find("\nopen OpBridge\n"); at != std::string::npos) {
        model.erase(at + 1, std::string_view{"open OpBridge\n"}.size());
      }
      rewrote = true;
    }
    if (rewrote) {
      std::ofstream(lgraph) << model;
    }
    std::istringstream text(model);
    for (std::string line; std::getline(text, line);) {
      if (line.starts_with(std::format("structure {}_state", base_))) {
        model_state_ = true;
      }
      if (line.starts_with(std::format("structure {}_edges", base_))) {
        unavailable_["model"] = "the model has several clock domains";
      }
      if (!line.starts_with("-- in_") && !line.starts_with("-- out_") && !line.starts_with("-- st_")) {
        continue;
      }
      const auto arrow = line.find(" -> ");
      if (arrow == std::string::npos) {
        continue;
      }
      const auto field = line.substr(3, arrow - 3);
      const auto port = line.substr(arrow + 4);
      (field.starts_with("in_") ? model_inputs_ : field.starts_with("out_") ? model_outputs_ : model_state_fields_).emplace(port, field);
    }
    if (model.contains(std::format("def {}_initState", base_))) {
      model_init_ = std::format("{}_initState", base_);
    }
    for (const auto& iom : read_io_memories(std::format("{}/model/{}_io.json", dir_, base_))) {
      for (auto& m : start_mems_) {
        if (m.loaded && (iom.inst == m.name || iom.sim == m.name)) {
          if (const auto f = model_state_fields_.find(iom.name); f != model_state_fields_.end()) {
            m.model_field = f->second;
          }
          m.aw = iom.aw;
          m.dw = iom.dw;
        }
      }
    }
    for (auto& m : start_mems_) {
      if (m.loaded && m.model_field.empty()) {
        unavailable_.try_emplace("model", std::format("the model has no state field for array {}", m.name));
      }
    }
    if (!unavailable_.contains("model")
        && lean(std::format("-R {} -o {} {}", quote(dir_ + "/model"), quote(std::format("{}/model/{}_Lgraph.olean", dir_, base_)), quote(lgraph)),
                dir_ + "/model/build.log")
               != 0) {
      unavailable_["model"] = std::format("lean does not accept the exported model: {}", tail_of(dir_ + "/model/build.log"));
    }
  }
  // The certificate's index of each array, for cert_run's `load:<file>:mem<k>`.
  if (cert_wanted) {
    for (const auto& iom : read_io_memories(std::format("{}/cert/{}_io.json", dir_, base_))) {
      for (auto& m : start_mems_) {
        if (m.loaded && (iom.inst == m.name || iom.sim == m.name)) {
          m.cert_mem = iom.ordinal;
          m.aw = iom.aw;
          m.dw = iom.dw;
        }
      }
    }
    for (const auto& m : start_mems_) {
      if (m.loaded && m.cert_mem < 0) {
        for (const auto* r : {"ir", "vc", "fp"}) {
          unavailable_.try_emplace(r, std::format("the certificate lists no memory for array {}", m.name));
        }
      }
    }
  }
}

// `lean` from the folder of formal/lean, so its toolchain is the one that built LEAN_PATH.
int Formal_replay::lean(const std::string& args, const std::string& log) const {
  const auto lp = std::format("{}/model:{}", dir_, lean_path_);
  const auto cmd = std::format("cd {} && LEAN_PATH={} {} {} > {} 2>&1", quote(toolchain_dir_.empty() ? dir_ : toolchain_dir_), quote(lp), quote(lean_), args,
                               quote(log));
  return std::system(cmd.c_str());
}

std::vector<Replay_run> Formal_replay::run(const Replay_stim& stim, const std::string& tag) { return run_all({stim}, tag).front(); }

std::vector<std::vector<Replay_run>> Formal_replay::run_all(const std::vector<Replay_stim>& stims, const std::string& tag) {
  std::vector<std::vector<Replay_run>> out(stims.size());
  std::map<std::string, std::vector<Replay_run>> by_route;
  for (const auto& r : routes_) {
    if (const auto it = unavailable_.find(r); it != unavailable_.end()) {
      by_route[r] = std::vector<Replay_run>(stims.size(), Replay_run{.route = r, .error = it->second, .steps = {}});
    } else if (r == "model") {
      by_route[r] = run_model_all(stims, tag);
    } else if (r == "sim") {
      for (size_t g = 0; g < stims.size(); ++g) {
        by_route[r].push_back(run_sim(stims[g], std::format("{}_{}", tag, g)));
      }
    }
  }
  std::vector<std::string> cert;
  for (const auto& r : routes_) {
    if ((r == "ir" || r == "vc" || r == "fp") && !unavailable_.contains(r)) {
      cert.push_back(r);
    }
  }
  if (!cert.empty()) {
    auto runs = run_cert_all(cert, stims, tag);
    for (size_t i = 0; i < cert.size(); ++i) {
      by_route[cert[i]] = std::move(runs[i]);
    }
  }
  for (const auto& r : routes_) {
    for (size_t g = 0; g < stims.size(); ++g) {
      out[g].push_back(by_route[r][g]);
    }
  }
  return out;
}

namespace {

// `STEP <g> <k> name=value ...` lines into runs[g].
void read_steps(const std::string& text, std::string_view head, std::vector<Replay_run>& runs) {
  std::istringstream lines(text);
  for (std::string line; std::getline(lines, line);) {
    if (!line.starts_with(head)) {
      continue;
    }
    std::istringstream words(line.substr(head.size()));
    size_t g = 0;
    size_t k = 0;
    if (!(words >> g >> k) || g >= runs.size()) {
      continue;
    }
    std::map<std::string, std::string> step;
    for (std::string kv; words >> kv;) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        step.emplace(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }
    runs[g].steps.push_back(std::move(step));
  }
}

}  // namespace

// The model the goals are stated over, stepped from the zero state: `<Unit>_comb`
// before the edge, `<Unit>_next` for the edge, the cycles of `after` and `out`.
// One `lean --run` steps every stimulus: they are read from a file at run time.
std::vector<Replay_run> Formal_replay::run_model_all(const std::vector<Replay_stim>& stims, const std::string& tag) {
  std::vector<Replay_run> runs(stims.size(), Replay_run{.route = "model", .error = {}, .steps = {}});
  const auto file = std::format("{}/model/Replay_{}.lean", dir_, tag);
  const auto data = std::format("{}/model/Replay_{}.txt", dir_, tag);
  std::string fields;
  std::vector<std::string> order;  // the inputs, in the columns of the data file
  for (const auto& [port, bits] : inputs_) {
    const auto f = model_inputs_.find(port);
    if (f == model_inputs_.end()) {
      continue;
    }
    fields += std::format("{}{} := BitVec.ofNat {} (v.getD {} 0)", fields.empty() ? "" : ", ", f->second, std::max(1, bits), order.size());
    order.push_back(port);
  }
  {
    std::ofstream d(data);
    for (size_t g = 0; g < stims.size(); ++g) {
      d << std::format("RUN {} {}\n", g, stims[g].cycles.size());
      for (const auto& [k, entries] : stims[g].images) {
        for (const auto& [at, v] : entries) {
          d << std::format("MEM {} {} {}\n", k, at, norm(v));
        }
      }
      for (const auto& cycle : stims[g].cycles) {
        std::string row;
        for (const auto& port : order) {
          const auto v = cycle.find(port);
          row += (row.empty() ? "" : " ") + (v == cycle.end() ? std::string{"0"} : norm(v->second));
        }
        d << row << "\n";
      }
    }
  }
  std::string print;
  for (const auto& port : outputs_) {
    if (const auto f = model_outputs_.find(port); f != model_outputs_.end()) {
      print += std::format(" {}={{o.{}.toNat}}", port, f->second);
    }
  }
  // The start contents of an array: written into the state before cycle 0.
  std::string set_mem;
  if (model_state_) {
    set_mem = std::format("def setMem (s : {0}_state) (k a v : Nat) : {0}_state :=\n  match k with\n", base_);
    for (size_t k = 0; k < start_mems_.size(); ++k) {
      const auto& m = start_mems_[k];
      if (m.loaded && !m.model_field.empty()) {
        set_mem += std::format("  | {0} => {{ s with {1} := LMem.writeIf true s.{1} (BitVec.ofNat {2} a) (BitVec.ofNat {3} v) }}\n", k, m.model_field, m.aw,
                               m.dw);
      }
    }
    set_mem += "  | _ => s\n\n";
  }
  std::ofstream(file) << std::format(
      "import {0}_Lgraph\nopen {0}_Lgraph\n\n"
      "def mkIn (v : Array Nat) : {0}_in := {{ (default : {0}_in){1} }}\n\n{7}"
      "def main (args : List String) : IO Unit := do\n"
      "  let lines ← IO.FS.lines (args.headD \"\")\n"
      "  let mut g := 0\n  let mut k := 0\n{2}"
      "  for line in lines do\n"
      "    let w := (line.splitOn \" \").filter (· ≠ \"\")\n"
      "    if w.headD \"\" == \"RUN\" then\n      g := (w.getD 1 \"0\").toNat!\n      k := 0\n{3}      continue\n{8}"
      "    let i := mkIn (w.toArray.map String.toNat!)\n    let o := {0}_comb i{4}\n"
      "    IO.println s!\"STEP {{g}} {{k}}{5}\"\n{6}    k := k + 1\n",
      base_, fields.empty() ? "" : " with " + fields, model_state_ ? std::format("  let mut s : {}_state := {}\n", base_, model_init_) : std::string{},
      model_state_ ? std::format("      s := {}\n", model_init_) : std::string{}, model_state_ ? " s" : "", print,
      model_state_ ? std::format("    s := {}_next i s\n", base_) : std::string{}, set_mem,
      model_state_ ? "    if w.headD \"\" == \"MEM\" then\n      s := setMem s (w.getD 1 \"0\").toNat! (w.getD 2 \"0\").toNat! (w.getD 3 \"0\").toNat!\n      continue\n"
                   : "");
  const auto log = std::format("{}/model/Replay_{}.log", dir_, tag);
  if (lean(std::format("--run {} {}", quote(file), quote(data)), log) != 0) {
    for (auto& run : runs) {
      run.error = std::format("lean --run failed: {}", tail_of(log));
    }
    return runs;
  }
  read_steps(read_text(log), "STEP ", runs);
  return runs;
}

// The routes of cert_run on the certificate: stim v1 in, `STEP k <outputs>` out.
// cert_run.lean runs once for every route and stimulus: a copy of it whose
// `main` takes a file of argument lists.
std::vector<std::vector<Replay_run>> Formal_replay::run_cert_all(const std::vector<std::string>& routes, const std::vector<Replay_stim>& stims,
                                                                 const std::string& tag) {
  std::vector<std::vector<Replay_run>> runs(routes.size());
  for (size_t i = 0; i < routes.size(); ++i) {
    runs[i] = std::vector<Replay_run>(stims.size(), Replay_run{.route = routes[i], .error = {}, .steps = {}});
  }
  const auto fail_all = [&](const std::string& why) {
    for (auto& rr : runs) {
      for (auto& run : rr) {
        run.error = why;
      }
    }
    return runs;
  };
  const auto io_text = read_text(std::format("{}/cert/{}_io.json", dir_, base_));
  rapidjson::Document io;
  io.Parse(io_text.c_str());
  if (io.HasParseError() || !io.IsObject() || !io.HasMember("inputs") || !io.HasMember("outputs")) {
    return fail_all("the certificate's _io.json cannot be read");
  }
  std::map<std::string, std::pair<int, int>> in;  // name -> ordinal, width
  for (const auto& e : io["inputs"].GetArray()) {
    if (!e.HasMember("free_value")) {
      in.emplace(e["name"].GetString(), std::make_pair(e["ordinal"].GetInt(), e["width"].GetInt()));
    }
  }
  std::vector<std::string> outs(io["outputs"].GetArray().Size());
  for (const auto& e : io["outputs"].GetArray()) {
    if (const auto k = static_cast<size_t>(e["ordinal"].GetInt()); k < outs.size()) {
      outs[k] = e["name"].GetString();
    }
  }
  std::vector<std::string> lines;  // one argument list per run, tab separated
  for (size_t g = 0; g < stims.size(); ++g) {
    const auto stim_file = std::format("{}/cert/{}_{}.stim", dir_, tag, g);
    std::ofstream f(stim_file);
    f << "stim v1\n# the inputs of a replay (lhd formal verify)\n";
    for (size_t k = 0; k < stims[g].cycles.size(); ++k) {
      for (const auto& [name, value] : stims[g].cycles[k]) {
        if (const auto it = in.find(name); it != in.end() && norm(value) != "0") {
          f << std::format("at {} in {} {} {}\n", k, it->second.first, it->second.second, norm(value));
        }
      }
    }
    std::string loads;  // the start contents of the arrays
    for (const auto& [k, entries] : stims[g].images) {
      if (k < start_mems_.size() && start_mems_[k].loaded && start_mems_[k].cert_mem >= 0 && !entries.empty()) {
        const auto img = std::format("{}/cert/{}_{}_m{}.hex", dir_, tag, g, k);
        write_image(img, entries);
        loads += std::format("\tload:{}:mem{}", img, start_mems_[k].cert_mem);
      }
    }
    for (const auto& route : routes) {
      const auto trace = std::format("{}/cert/{}_{}_{}", dir_, tag, g, route);
      fs::remove_all(trace);
      lines.push_back(std::format("{}/cert/{}.dcert\tstim:{}\tmax:{}\troute:{}\tinit:zero{}\ttrace:{}", dir_, base_, stim_file, stims[g].cycles.size(),
                                  route, loads, trace));
    }
  }
  const auto log = std::format("{}/cert/{}.log", dir_, tag);
  bool batched = false;
  if (cert_run_.ends_with(".lean")) {
    const std::string sig = "def main (args : List String) : IO UInt32 := do";
    if (auto text = read_text(cert_run_); text.contains(sig)) {
      text.replace(text.find(sig), sig.size(), "def certRunMain (args : List String) : IO UInt32 := do");
      text += "\n/-- Every argument list of the file, one per line, tab separated. -/\n"
              "def main (args : List String) : IO UInt32 := do\n"
              "  for line in (← IO.FS.lines (args.headD \"\")) do\n"
              "    if line.isEmpty then continue\n"
              "    let r ← certRunMain (line.splitOn \"\\t\")\n"
              "    IO.println s!\"BATCH {r}\"\n"
              "  return 0\n";
      const auto batch = std::format("{}/cert/CertRunBatch.lean", dir_);
      std::ofstream(batch) << text;
      const auto list = std::format("{}/cert/{}.runs", dir_, tag);
      std::ofstream lf(list);
      for (const auto& l : lines) {
        lf << l << "\n";
      }
      lf.close();
      if (lean(std::format("--run {} {}", quote(batch), quote(list)), log) != 0) {
        return fail_all(std::format("cert_run failed: {}", tail_of(log)));
      }
      batched = true;
    }
  }
  if (!batched) {
    for (const auto& l : lines) {
      std::string args;
      for (const auto& a : str_split(l, '\t')) {
        args += " " + quote(a);
      }
      const int st = cert_run_.ends_with(".lean") ? lean(std::format("--run {}{}", quote(cert_run_), args), log + ".one")
                                                  : std::system(std::format("{}{} > {} 2>&1", quote(cert_run_), args, quote(log + ".one")).c_str());
      if (st != 0) {
        return fail_all(std::format("cert_run failed: {}", tail_of(log + ".one")));
      }
    }
  }
  for (size_t g = 0; g < stims.size(); ++g) {
    for (size_t i = 0; i < routes.size(); ++i) {
      const auto trace = std::format("{}/cert/{}_{}_{}/steps.trace", dir_, tag, g, routes[i]);
      if (!fs::exists(trace)) {
        runs[i][g].error = std::format("cert_run route:{} wrote no trace: {}", routes[i], tail_of(log));
        continue;
      }
      std::istringstream text(read_text(trace));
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
        runs[i][g].steps.push_back(std::move(step));
      }
    }
  }
  return runs;
}

// `lhd sim` on the same graph: a test drives the inputs of each cycle, and
// `--probe` reads the outputs during the cycle, which is before the edge
// (sim/formats/trace.md; a `puts` before `step` would still see the inputs of
// the cycle before).
Replay_run Formal_replay::run_sim(const Replay_stim& stim, const std::string& tag) {
  Replay_run run{.route = "sim", .error = {}, .steps = {}};
  // lhd sim reads each array's start contents from its file at power-on.
  for (size_t k = 0; k < start_mems_.size(); ++k) {
    if (start_mems_[k].loaded) {
      const auto it = stim.images.find(k);
      write_image(start_mems_[k].image, it == stim.images.end() ? std::map<uint64_t, std::string>{} : it->second);
    }
  }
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
  const auto cmd = std::format("{} sim lg:{} {} --workdir {} --probe {} --set sim.init_zero=true --set sim.learn=off --diag-fmt pretty > {} 2>&1",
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
  // Every goal's stimulus first, so each Lean route runs once for all of them.
  struct Pending {
    Goal_replay g;
    size_t at = 0;
    size_t from = 0;
    std::vector<std::string> open;
  };
  std::vector<Pending> pending;
  std::vector<Replay_stim> stims;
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
    // The start state: each register at the value the solver started it at,
    // through its start input in cycle 0.
    std::map<std::string, const livehd::lec::Witness_in*> start_of;
    for (const auto& w : tr.start_regs) {
      start_of.emplace(w.name, &w);
    }
    std::vector<std::string> open;
    bool no_start = false;  // a register or array no reset sets, and a trace without a start state
    if (!stim.cycles.empty() && !replay.start_regs().empty()) {
      stim.cycles.front()[std::string{Formal_replay::k_start}] = "1";
      given_inputs.insert(std::string{Formal_replay::k_start});
    }
    for (const auto& reg : replay.start_regs()) {
      const livehd::lec::Witness_in* w = nullptr;
      for (const auto& k : reg.keys) {
        if (const auto it = start_of.find(k); it != start_of.end() && w == nullptr) {
          w = it->second;
        }
      }
      given_inputs.insert(reg.port);
      if (w != nullptr && !stim.cycles.empty()) {
        stim.cycles.front()[reg.port] = w->value;
      } else if (reg.no_reset && tr.start_known) {
        open.push_back("the start of " + reg.name);  // the solver chose it, and the trace does not say what
      } else if (reg.no_reset) {
        no_start = true;
      }
    }
    // Each array from the contents the solver started it with.
    for (size_t k = 0; k < replay.start_mems().size(); ++k) {
      const auto& m = replay.start_mems()[k];
      if (m.reset) {
        continue;
      }
      const auto a = std::ranges::find_if(tr.start_arrays, [&](const auto& x) { return !x.name.empty() && x.name == livehd::lec::canon_flop_name(m.name); });
      if (a == tr.start_arrays.end()) {
        if (tr.start_known) {
          open.push_back("the start of array " + m.name);
        } else {
          no_start = true;
        }
        continue;
      }
      std::map<uint64_t, std::string> img;
      if (norm(a->fill) != "0") {
        for (int e = 0; e < m.size; ++e) {
          img[static_cast<uint64_t>(e)] = norm(a->fill);
        }
      }
      for (const auto& [addr, v] : a->entries) {
        const auto ix = static_cast<uint64_t>(std::stoull(addr));
        if (norm(v) == "0") {
          img.erase(ix);
        } else {
          img[ix] = norm(v);
        }
      }
      if (img.empty()) {
        continue;
      }
      if (m.loaded) {
        stim.images[k] = std::move(img);
      } else {
        open.push_back(std::format("the start of array {} ({})", m.name, m.why));
      }
    }
    if (no_start) {
      open.push_back("the start state, which a trace of the ABC engine does not report");
    }
    // What else the trace leaves to the replay: inputs it does not give (a
    // closed child's outputs, an unknown constant), and registers the replay
    // cannot start (a fluid flop, a register of several stages).
    for (const auto& [name, bits] : replay.inputs()) {
      if (!given_inputs.contains(name)) {
        open.push_back("input " + name);
      }
    }
    for (const auto& u : replay.unstarted()) {
      open.push_back("the start of " + u);
    }
    pending.push_back(Pending{.g = std::move(g), .at = at, .from = from, .open = std::move(open)});
    stims.push_back(std::move(stim));
  }
  const auto all = stims.empty() ? std::vector<std::vector<Replay_run>>{} : replay.run_all(stims, "g");
  for (size_t pi = 0; pi < pending.size(); ++pi) {
    auto& g = pending[pi].g;
    const auto& runs = all[pi];
    const size_t at = pending[pi].at;
    const size_t from = pending[pi].from;
    const auto& open = pending[pi].open;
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
  std::vector<Replay_stim> stims;
  for (int t = 0; t < traces; ++t) {
    Replay_stim stim;
    for (int k = 0; k < reset + cycles; ++k) {
      std::map<std::string, std::string> c;
      for (const auto& [name, bits] : replay.inputs()) {
        if (name == goals.reset) {
          c.emplace(name, (k < reset) != goals.reset_low ? "1" : "0");
        } else if (name == Formal_replay::k_start) {
          c.emplace(name, k == 0 ? "1" : "0");  // a random start state, then the unit as it is
        } else {
          c.emplace(name, random_value(rng, bits));
        }
      }
      stim.cycles.push_back(std::move(c));
    }
    stims.push_back(std::move(stim));
  }
  const auto all = stims.empty() ? std::vector<std::vector<Replay_run>>{} : replay.run_all(stims, "t");
  for (int t = 0; t < traces; ++t) {
    const auto& runs = all[static_cast<size_t>(t)];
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
