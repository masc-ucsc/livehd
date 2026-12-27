// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lhd_formal_lean.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>

#include "cell.hpp"
#include "inline_sub.hpp"
#include "lean_format.hpp"
#include "lhd_kernel_internal.hpp"
#include "node_util.hpp"
#include "occurrence_materialize.hpp"

namespace lhd {

namespace {

namespace gu = livehd::graph_util;

constexpr std::string_view k_unit = "__ct_unit";

hhds::Pin_class driver_of(const hhds::Node_class& node, std::string_view port) {
  const auto io = node.get_subnode_io();
  const auto pid = io->get_input_port_id(port);
  for (const auto& sink : node.inp_sorted_pins()) {
    if (sink.get_port_id() == pid) {
      for (const auto& d : sink.get_driver_pins()) {
        return d;
      }
    }
  }
  return {};
}

// Every component is quoted: a goal may be named `end` or `at`.
std::string lean_name(std::string_view dotted) {
  std::string out;
  std::string part;
  const auto flush = [&] {
    if (!part.empty()) {
      out += (out.empty() ? "«" : ".«") + part + "»";
      part.clear();
    }
  };
  for (const char c : dotted) {
    if (c == '.') {
      flush();
    } else {
      part += std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' ? c : '_';
    }
  }
  flush();
  return out;
}

}  // namespace

Lean_goals lower_lean_goals(const std::shared_ptr<hhds::Graph>& design) {
  Lean_goals out;
  out.library = std::make_shared<hhds::GraphLibrary>();
  auto* from = design->get_io()->get_library();
  // A property and a module with no source are only a set of ports.
  for (const auto& def : design->definitions().graphs()) {
    for (const auto node : def->body().nodes()) {
      const auto sio = gu::type_op_of(node) == Ntype_op::Sub ? node.get_subnode_io() : nullptr;
      if (sio == nullptr || node.get_subnode_graph() != nullptr || out.library->find_io(sio->get_name())) {
        continue;
      }
      const auto neo = out.library->create_io(sio->get_name());
      for (const auto& d : sio->get_input_pin_decls()) {
        neo->add_input(d.name, d.port_id, d.loop_break);
        neo->set_bits(d.name, d.bits);
        neo->set_unsign(d.name, d.unsign);
      }
      for (const auto& d : sio->get_output_pin_decls()) {
        neo->add_output(d.name, d.port_id, d.loop_break);
        neo->set_bits(d.name, d.bits);
        neo->set_unsign(d.name, d.unsign);
      }
    }
  }
  for (const auto& def : design->definitions().graphs()) {
    if (!out.library->copy_from(*from, def->get_name())) {
      throw Lhd_error{"internal", std::format("lean goals: could not copy '{}'", def->get_name()), "report a LiveHD bug with the design"};
    }
  }
  const auto io = out.library->find_io(design->get_name());
  out.graph = io ? io->get_graph() : nullptr;
  if (!out.graph) {
    throw Lhd_error{"internal", "lean goals: the copy of the top has no body", "report a LiveHD bug with the design"};
  }
  auto* g = out.graph.get();
  hhds::Port_id next = 1;
  for (const auto& d : io->decls_in_port_order()) {
    next = std::max<hhds::Port_id>(next, d.decl->port_id + 1);
  }

  // The hierarchy goes; the proof of a closed child, kept beside its contract, is
  // the business of that child's own files.
  std::map<uint64_t, std::string> at;  // instance or property -> the path it is under
  std::vector<hhds::Node_class> work;
  const auto collect = [&](const std::vector<hhds::Node_class>& subs, const std::string& path) {
    for (const auto& n : subs) {
      at[static_cast<uint64_t>(n.get_debug_nid())] = path;
      work.push_back(n);
    }
  };
  std::vector<hhds::Node_class> subs;
  for (const auto node : g->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      subs.push_back(node);
    }
  }
  collect(subs, "");
  std::vector<hhds::Node_class> props;
  std::vector<hhds::Node_class> boxes;
  std::vector<hhds::Node_class> dead;
  gu::Host_inliner inliner(g, "formal.lean");
  for (size_t i = 0; i < work.size(); ++i) {
    const auto node = work[i];
    const auto path = at[static_cast<uint64_t>(node.get_debug_nid())];
    if (gu::is_property_marker(node)) {
      const auto sio = node.get_subnode_io();
      (sio != nullptr && sio->get_name() == gu::fproperty_module_name ? props : dead).push_back(node);
      continue;
    }
    const auto name = std::string{gu::node_name_of(node)};
    const auto leaf = name.substr(name.rfind('.') == std::string::npos ? 0 : name.rfind('.') + 1);
    if (leaf == k_unit) {
      dead.push_back(node);
      continue;
    }
    const auto body = node.get_subnode_graph();
    if (!body) {
      boxes.push_back(node);
      continue;
    }
    if (node.is_loop_subnode()) {  // a rolled loop: one instance per iteration
      inliner.flush();
      std::vector<hhds::Node_class> iterations;
      if (!gu::materialize_occurrence(g, node, "formal.lean", &iterations)) {
        throw Lhd_error{"unsupported", std::format("lean goals: the loop '{}' cannot be unrolled", name), "export the unit on its own with --top"};
      }
      collect(iterations, path);
      continue;
    }
    std::vector<hhds::Node_class> clones;
    const auto under = leaf.empty() ? path : path.empty() ? leaf : path + "." + leaf;
    if (!inliner.splice(node, &clones)) {
      throw Lhd_error{"unsupported", std::format("lean goals: instance '{}' cannot be flattened", under), "export the unit on its own with --top"};
    }
    collect(clones, under);
  }
  inliner.flush();

  // A value nobody set is any value, like the output of a module with no source.
  int free = 0;
  const auto free_input = [&](const std::string& what, int32_t bits, bool is_unsigned) {
    const auto port = std::format("free{}_{}", free++, lean_export::sanitize_lean(what));
    io->add_input(port, next++);
    io->set_bits(port, bits);
    io->set_unsign(port, is_unsigned);
    auto in = g->get_input_pin(port);
    if (is_unsigned) {
      gu::set_ubits(in, bits);
    } else {
      gu::set_sbits(in, bits);
    }
    return in;
  };
  for (const auto& box : boxes) {
    const auto sio = box.get_subnode_io();
    for (const auto& decl : sio->get_output_pin_decls()) {
      std::vector<hhds::Edge_class> uses;
      hhds::Pin_class old;
      for (const auto& e : box.out_edges()) {
        if (e.driver.get_port_id() == decl.port_id) {
          old = e.driver;
          uses.push_back(e);
        }
      }
      if (uses.empty()) {
        continue;
      }
      const auto in = free_input(decl.name, gu::bits_of(old) != 0 ? gu::bits_of(old) : std::max<int32_t>(1, static_cast<int32_t>(decl.bits)), decl.unsign);
      for (const auto& e : uses) {
        const auto sink = e.sink;
        e.del_edge();
        in.connect_sink(sink);
      }
    }
    dead.push_back(box);
  }

  std::set<std::string> resets;
  for (const auto node : g->body().nodes()) {
    if (!gu::is_type_flop(node)) {
      continue;
    }
    const auto pin = gu::get_driver_of_sink_name(node, "reset_pin");
    if (!pin.is_invalid() && gu::is_graph_input_pin(pin) && resets.insert(std::string{pin.get_pin_name()}).second) {
      const auto low = gu::get_driver_of_sink_name(node, "negreset");
      out.reset = pin.get_pin_name();
      out.reset_low = !low.is_invalid() && low.is_const() && !gu::const_of(low).is_known_false();
    }
  }
  if (resets.size() > 1) {
    throw Lhd_error{"unsupported", std::format("lean goals: the unit has {} resets", resets.size()), "a run from reset is stated for one"};
  }

  for (const auto& p : props) {
    const auto cond = driver_of(p, "cond");
    const auto raw = std::string{gu::node_name_of(p)};
    const auto a = raw.find('\x1f');
    const auto b = a == std::string::npos ? a : raw.find('\x1f', a + 1);
    dead.push_back(p);
    if (cond.is_invalid() || b == std::string::npos) {
      continue;
    }
    const auto kind = raw.substr(0, a);
    Lean_goals::Item item;
    item.loc = raw.substr(a + 1, b - a - 1);
    item.name = raw.substr(b + 1);
    if (item.name.size() >= 2 && item.name.front() == '\'' && item.name.back() == '\'') {
      item.name = item.name.substr(1, item.name.size() - 2);
    }
    item.instance = at[static_cast<uint64_t>(p.get_debug_nid())];
    item.assume = kind.starts_with("assume_nocheck");  // a plain `assume` is a goal as well
    item.port = std::format("{}{}", item.assume ? "given" : "goal", out.items.size());
    io->add_output(item.port, next++);
    io->set_bits(item.port, 1);
    io->set_unsign(item.port, true);
    cond.connect_sink(g->get_output_pin(item.port));
    out.items.push_back(std::move(item));
  }
  for (const auto& n : dead) {
    n.del_node();
  }

  std::vector<hhds::Pin_class> unknown;  // sinks
  std::vector<hhds::Pin_class> no_reset;
  for (const auto node : g->body().nodes()) {
    if (gu::is_builtin_node(node)) {
      continue;
    }
    bool nil = false;
    std::vector<hhds::Pin_class> reset;
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto port = gu::is_type_flop(node) ? sink.get_pin_name() : std::string_view{};
      const auto from_pin = sink.get_driver_pin();
      const bool x = from_pin.is_const() && gu::const_of(from_pin).has_unknowns();
      if (port == "reset_pin" || port == "initial") {
        nil |= port == "initial" && x;
        reset.push_back(sink);
      } else if (x) {
        unknown.push_back(sink);
      }
    }
    if (nil) {  // reset does not touch it
      no_reset.insert(no_reset.end(), reset.begin(), reset.end());
    }
  }
  for (const auto& sink : no_reset) {
    sink.del_sink();
  }
  for (const auto& sink : unknown) {
    const auto in = free_input("nil", std::max<int32_t>(1, static_cast<int32_t>(gu::const_of(sink.get_driver_pin()).get_signed_bits())), false);
    sink.del_sink();
    in.connect_sink(sink);
  }
  return out;
}

namespace {

// The result of the solver for a goal of the lowered unit, if it checked it.
const livehd::lec::Prop_result* result_of(const Lean_goals::Item& item, const livehd::lec::Verify_result& r) {
  const auto it = std::ranges::find_if(r.props, [&](const livehd::lec::Prop_result& p) {
    return p.instance == item.instance && p.loc == item.loc && (p.msg == item.name || p.msg == "'" + item.name + "'");
  });
  return it == r.props.end() ? nullptr : &*it;
}

}  // namespace

std::map<const livehd::lec::Prop_result*, std::string> lean_goal_ports(const Lean_goals& goals, const livehd::lec::Verify_result& r) {
  std::map<const livehd::lec::Prop_result*, std::string> out;
  for (const auto& item : goals.items) {
    if (const auto* p = result_of(item, r); p != nullptr && !item.assume) {
      out.emplace(p, item.port);
    }
  }
  return out;
}

std::string write_lean_goals(const Lean_goals& goals, const livehd::lec::Verify_result& r, const std::string& unit, const std::string& dir, int reset_cycles,
                             Lean_names& names) {
  const auto base = lean_export::sanitize_lean(unit);
  const auto path = std::format("{}/{}_Goals.lean", dir, base);
  std::string hyps;
  std::string body;
  if (!goals.reset.empty()) {
    const auto in = "in_" + lean_export::sanitize_lean(goals.reset);
    hyps += std::format("  reset_on : ∀ k, k < {} → (i k).{} = {}\n", reset_cycles, in, goals.reset_low ? 0 : 1);
    hyps += std::format("  reset_off : ∀ k, {} ≤ k → (i k).{} = {}\n", reset_cycles, in, goals.reset_low ? 1 : 0);
  }
  std::map<std::string, int> used;
  int given = 0;
  for (const auto& item : goals.items) {
    auto name = item.name.empty() ? "at." + item.loc.substr(item.loc.rfind('/') == std::string::npos ? 0 : item.loc.rfind('/') + 1) : item.name;
    if (!item.instance.empty()) {
      name = item.instance + "." + name;
    }
    if (item.assume) {
      hyps += std::format("  /-- {} at {} -/\n  given{} : ∀ k, {} ≤ k → k ≤ n → (out i s k).out_{} = 1\n", name, item.loc, given++, reset_cycles, item.port);
      continue;
    }
    if (const int n = used[name]++; n > 0) {
      name += std::format(".{}", n + 1);
    }
    const auto* it = result_of(item, r);
    const auto full = lean_name(unit + "." + name);
    if (it != nullptr) {
      names.emplace(it, full);
    }
    const auto* said = it == nullptr                                  ? "not checked in this run"
                       : it->verdict == livehd::lec::Verdict::Refuted ? "refuted by the solver"
                       : it->verdict != livehd::lec::Verdict::Proven  ? "open"
                       : it->unbounded                                ? "proven by the solver"
                                                                      : "proven by the solver up to a bound";
    body += std::format("\n/-- {}: {}{} -/\ndef {} : Prop :=\n  ∀ i s n, {} ≤ n → Run i s n → (out i s n).out_{} = 1\n", item.loc, said,
                        it == nullptr || it->cone_digest.empty() ? "" : ", digest " + it->cone_digest, full, reset_cycles, item.port);
  }
  std::ofstream f(path);
  f << std::format(
      "/-\n  Generated by `lhd formal verify`: one statement for each goal of `{0}`, over\n  every run of the exported model from reset. A closed child is any value its\n"
      "  contract allows.\n-/\nimport {0}_Lgraph\n\nnamespace Goals\n\nnamespace Model\nopen {0}_Lgraph\n\n"
      "/-- The state at the start of cycle `n`. -/\ndef after (i : Nat → {0}_in) (s : {0}_state) : Nat → {0}_state\n  | 0 => s\n  | n + 1 => {0}_next (i n) (after i s n)\n\n"
      "def out (i : Nat → {0}_in) (s : {0}_state) (n : Nat) : {0}_out :=\n  {0}_comb (i n) (after i s n)\n\n"
      "/-- What a run up to cycle `n` takes as given. -/\nstructure Run (i : Nat → {0}_in) (s : {0}_state) (n : Nat) : Prop where\n{1}\nend Model\n\nopen Model\n{2}\nend Goals\n",
      base, hyps, body);
  if (!f) {
    throw Lhd_error{"config", std::format("could not write {}", path), ""};
  }
  return path;
}

std::map<const livehd::lec::Prop_result*, std::vector<std::string>> check_lean_proofs(const Lean_names& names, const std::string& unit, const std::string& dir,
                                                                                      const std::string& proofs, const std::string& scratch) {
  namespace fs = std::filesystem;
  const auto base = lean_export::sanitize_lean(unit);
  if (!fs::exists(proofs)) {
    throw Lhd_error{"missing_file", std::format("formal.proofs: cannot read '{}'", proofs), "a Lean file with one theorem for each goal it proves"};
  }
  fs::remove_all(scratch);
  fs::create_directories(scratch);
  const auto* old = std::getenv("LEAN_PATH");
  const auto quote = [](const std::string& s) {
    std::string out = "'";
    for (const char ch : s) {
      out += ch == '\'' ? std::string{"'\\''"} : std::string(1, ch);
    }
    return out + "'";
  };
  const auto lean = [&](const std::string& module) {
    const auto log = std::format("{}/{}.log", scratch, module);
    const auto cmd = std::format("cd {0} && LEAN_PATH={1} lean -o {2}.olean {2}.lean > {2}.log 2>&1", quote(scratch),
                                 quote("." + (old == nullptr || *old == 0 ? std::string{} : ":" + std::string{old})), module);
    const bool ok = std::system(cmd.c_str()) == 0;
    if (!ok) {
      std::ifstream in(log);
      const std::string text{std::istreambuf_iterator<char>(in), {}};
      throw Lhd_error{"dependency", std::format("lean does not accept {}.lean: {}", module, text.substr(0, 400)),
                      "LEAN_PATH must name the build of LeanSemanticPrimitives (formal/lean), and the proofs must compile"};
    }
  };
  for (const auto* suffix : {"_Lgraph", "_Goals"}) {
    fs::copy_file(std::format("{}/{}{}.lean", dir, base, suffix), std::format("{}/{}{}.lean", scratch, base, suffix));
    lean(base + suffix);
  }
  fs::copy_file(proofs, scratch + "/LhdProofs.lean");
  lean("LhdProofs");
  // The proof file may have added declarations the kernel never saw: replay it.
  const auto path = quote("." + (old == nullptr || *old == 0 ? std::string{} : ":" + std::string{old}));
  if (std::system(std::format("cd {} && LEAN_PATH={} leanchecker LhdProofs > LhdReplay.log 2>&1", quote(scratch), path).c_str()) != 0) {
    std::ifstream in(scratch + "/LhdReplay.log");
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    throw Lhd_error{"dependency", std::format("the Lean kernel does not accept the compiled {}: {}", proofs, text.substr(0, 400)),
                    "every declaration must pass the kernel (`leanchecker`, which comes with Lean)"};
  }
  // Judged by a program that only reads the compiled file, so none of its syntax
  // counts there. What the kernel decides is printed before any code of it runs.
  std::vector<const livehd::lec::Prop_result*> order;
  {
    std::string list;
    for (const auto& [prop, name] : names) {
      list += std::format("{}(`Goals.{}, `{})", order.empty() ? "" : ", ", name, name);
      order.push_back(prop);
    }
    std::ofstream f(scratch + "/LhdCheck.lean");
    f << "import Lean\nopen Lean Meta\n\ndef goals : List (Name × Name) := [" << list << "]\n"
      << R"LEAN(
/-- Every axiom behind a constant, from the terms themselves. -/
partial def axioms (env : Environment) (n : Name) : StateM (NameSet × List AxiomVal) Unit := do
  if (← get).1.contains n then return
  modify fun (seen, found) => (seen.insert n, found)
  let some ci := env.find? n | return
  let visit (e : Expr) := e.getUsedConstants.forM (axioms env)
  visit ci.type
  match ci with
  | .axiomInfo i => modify fun (seen, found) => (seen, i :: found)
  | .inductInfo i => i.ctors.forM (axioms env)
  | _ => if let some v := ci.value? (allowOpaque := true) then visit v

/-- The axioms of the form `c = true` a proof uses, or none if it is not a proof. -/
def judge (env : Environment) (goal thm : Name) : Option (List (Name × Expr)) := do
  let .thmInfo t ← env.find? thm | none
  guard (t.type == mkConst goal)
  let (_, (_, found)) := (axioms env thm).run ({}, [])
  let own := found.filter fun a => a.name != ``propext && a.name != ``Classical.choice && a.name != ``Quot.sound
  own.mapM fun a => do
    guard ((a.name.toString.splitOn "._native.").length > 1 && a.levelParams.isEmpty)
    let (_, c, v) ← a.type.eq?
    guard (v == mkConst ``Bool.true)
    return (a.name, c)

/-- Lean compiled `c` and ran it to make the axiom: do it again. -/
unsafe def runs (c : Expr) : MetaM Bool := evalExpr Bool (mkConst ``Bool) c

unsafe def main : IO Unit := do
  initSearchPath (← findSysroot)
  let files : Array Import := #[{module := `)LEAN"
      << base << R"LEAN(_Goals}, {module := `LhdProofs}]
  let env ← importModules files {}
  let mut later := []
  for ((goal, thm), n) in goals.zipIdx do
    match judge env goal thm with
    | none => IO.println s!"goal {n} no"
    | some [] => IO.println s!"goal {n} yes"
    | some code =>
      IO.println s!"goal {n} code"
      for (a, _) in code do IO.println s!"axiom {n} {a}"
      later := (n, code) :: later
  if later.isEmpty then return
  enableInitializersExecution
  let env ← importModules files {} (loadExts := true)
  for (n, code) in later do
    let ok ← code.allM fun (_, c) => do
      try
        let (r, _) ← (runs c).toIO {fileName := "", fileMap := default} {env}
        return r
      catch _ => return false
    if ok then IO.println s!"ran {n}"
)LEAN";
  }
  const auto log = scratch + "/LhdCheck.log";
  if (std::system(std::format("cd {} && LEAN_PATH={} lean --run LhdCheck.lean > LhdCheck.log 2>&1", quote(scratch), path).c_str()) != 0) {
    std::ifstream in(log);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    throw Lhd_error{"dependency", std::format("could not check the axioms of {}: {}", proofs, text.substr(0, 400)),
                    "LhdCheck.lean needs the `Lean` library of the toolchain"};
  }
  std::map<const livehd::lec::Prop_result*, std::vector<std::string>> out;
  std::map<size_t, std::string> verdict;
  std::map<size_t, std::vector<std::string>> axioms;
  std::ifstream in(log);
  for (std::string line; std::getline(in, line);) {
    std::istringstream words(line);
    std::string what;
    size_t n = 0;
    std::string rest;
    if (!(words >> what >> n) || n >= order.size()) {
      continue;
    }
    words >> rest;
    if (what == "goal") {
      verdict.emplace(n, rest);  // the first one counts
    } else if (what == "axiom") {
      axioms[n].push_back(rest);
    } else if (what == "ran" && verdict[n] == "code") {
      out.emplace(order[n], axioms[n]);
    }
  }
  for (const auto& [n, v] : verdict) {
    if (v == "yes") {
      out.emplace(order[n], std::vector<std::string>{});
    }
  }
  return out;
}

}  // namespace lhd
